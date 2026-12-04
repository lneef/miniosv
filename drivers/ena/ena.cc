/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2015-2020 Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>

#include <osv/aligned_new.hh>
#include <osv/debug.h>
#include <osv/rcu.hh>

#include "ena.hh"

namespace {

namespace admin = ena::admin;
namespace regs = ena::regs;

// The version of the DPDK driver this one is derived from.
constexpr u32 drv_module_ver_major = 2;
constexpr u32 drv_module_ver_minor = 11;
constexpr u32 drv_module_ver_subminor = 0;

constexpr const char *ena_host_version = "MiniOSv";

// The host OS type the DPDK driver reports.
constexpr u32 host_os_type = 3;

// The device wants its completion rings aligned to a page.
constexpr size_t cdesc_ring_alignment = 4096;

// max_wide_llq_depth of a device without the double-sized memory BAR.
constexpr u32 max_wide_llq_depth_unsupported = 0;

// More queue pairs than this are not used, whatever the device offers.
constexpr u32 max_io_queue_pairs = 128;

// The MSI-X entry of a queue without an interrupt, as in the DPDK driver.
constexpr u32 msix_entry_none = std::numeric_limits<u32>::max();

// BARs are numbered from 1.
constexpr int pci_bar_count = 6;

// apic_driver::compose_msix() takes the destination as u8.
constexpr u32 max_msix_apic_id = std::numeric_limits<u8>::max();

// The layout of admin::aq_feature_id::max_queues_ext this driver reads.
constexpr u8 max_queue_ext_version = 1;

// The device reads the host info as one page.
constexpr size_t host_info_size = 4096;

// For a device that names no unit of its interrupt delays, in microseconds.
constexpr u16 default_irq_delay_resolution = 1;

constinit std::array<ena_adapter *, 32> ena_adapters{};

// What the probe reads from the device.
struct ena_dev_features {
  admin::queue_feature_desc max_queues;
  admin::queue_ext_feature_desc max_queue_ext;
  admin::device_attr_feature_desc dev_attr;
  admin::feature_aenq_desc aenq;
  admin::feature_offload_desc offload;
  admin::feature_llq_desc llq;
};

// Zeroed memory for the data of one admin command, `virt` NULL on failure.
template <class T> struct ctrl_buf {
  explicit ctrl_buf(size_t count = 1)
      : bytes(count * sizeof(T)), virt(static_cast<T *>(ena::dma_alloc(
                                      bytes, ena::cache_line_size, &phys))) {}
  ~ctrl_buf() { ena::dma_free(virt); }

  ctrl_buf(const ctrl_buf &) = delete;
  ctrl_buf &operator=(const ctrl_buf &) = delete;

  u32 bytes;
  ena::dma_addr_t phys;
  T *virt;
};

// The Microsoft RSS verification key as the device takes it.
constexpr auto ena_rss_key = [] {
  std::array<u8, sizeof(admin::feature_rss_flow_hash_control::key)> key = {
      0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67,
      0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0, 0xd0, 0xca, 0x2b, 0xcb,
      0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3, 0x80, 0x30,
      0xf2, 0x0c, 0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
  };

  // The ENA HW interprets the key in reverse byte order.
  std::ranges::reverse(key);
  return key;
}();

// What the RSS hash of a protocol is computed over.
struct rss_hash_input {
  admin::flow_hash_proto proto;
  u16 fields;
};

constexpr auto rss_hash_inputs = [] {
  using enum admin::flow_hash_fields;
  using enum admin::flow_hash_proto;
  constexpr u16 l2 = l2_da | l2_sa;
  constexpr u16 l3 = l3_sa | l3_da;
  constexpr u16 l4 = l3 | l4_dp | l4_sp;

  // Addresses and ports for TCP and UDP, addresses for other IP traffic.
  return std::to_array<rss_hash_input>({
      {tcp4, l4},
      {udp4, l4},
      {tcp6, l4},
      {udp6, l4},
      {ip4, l3},
      {ip6, l3},
      {ip4_frag, l3},
      {not_ip, l2},
  });
}();

// The entries of the indirection table are 16-bit queue ids.
constexpr u16 max_rss_table_log_size = 16;

// admin::feature_rss_ind_table::inline_index when the whole table is set.
constexpr u32 rss_no_inline_entry = std::numeric_limits<u32>::max();

// Called by ena::poll_aenq() for every event the device has posted.
void ena_handle_aenq_event(struct ena_adapter *adapter,
                           const admin::aenq_entry &event) {
  switch (event.aenq_common_desc.group) {
  case admin::aenq_group::link_change: {
    auto *desc = reinterpret_cast<const admin::aenq_link_change_desc *>(&event);

    adapter->link_status =
        desc->flags & admin::aenq_link_change_desc::link_status.mask;
    break;
  }
  case admin::aenq_group::conf_notifications: {
    auto *desc =
        reinterpret_cast<const admin::aenq_conf_notifications_desc *>(&event);

    for (u64 bitmap = desc->notifications_bitmap; bitmap; bitmap &= bitmap - 1)
      tprintf_w("ena", "Sub-optimal configuration notification code: %d",
                std::countr_zero(bitmap) + 1);
    break;
  }
  default:
    tprintf_e("ena",
              "Unknown event was received or event with unimplemented handler");
  }
}

void ena_config_host_info(struct ena_adapter *adapter) {
  admin::set_feat_cmd cmd = {};
  admin::set_feat_resp resp;
  int rc;

  adapter->host_info = ena::dma_buf(host_info_size);
  if (!adapter->host_info) {
    tprintf_e("ena", "Cannot allocate host info");
    return;
  }

  auto *host_info = adapter->host_info.as<admin::host_info>();

  host_info->ena_spec_version =
      regs::version::major_version.prep(ena::spec_version_major) |
      regs::version::minor_version.prep(ena::spec_version_minor);
  host_info->os_type = host_os_type;
  strlcpy((char *)host_info->kernel_ver_str, ena_host_version,
          sizeof(host_info->kernel_ver_str));
  strlcpy((char *)host_info->os_dist_str, ena_host_version,
          sizeof(host_info->os_dist_str));
  host_info->driver_version =
      admin::host_info::major.prep(drv_module_ver_major) |
      admin::host_info::minor.prep(drv_module_ver_minor) |
      admin::host_info::sub_minor.prep(drv_module_ver_subminor);
  host_info->num_cpus = sched::cpus.size();

  host_info->driver_supported_features =
      admin::host_info::rx_offset.mask |
      admin::host_info::interrupt_moderation.mask |
      admin::host_info::rss_configurable_function_key.mask;

  // This runs before the device's features are read, so the command is not
  // checked against them.
  cmd.aq_common_descriptor.opcode = admin::aq_opcode::set_feature;
  cmd.feat_common.feature_id = admin::aq_feature_id::host_attr_config;

  rc = adapter->admin.set_mem_addr(cmd.u.host_attr.os_info_ba,
                                   adapter->host_info.phys());
  if (!rc)
    rc = adapter->admin.exec(cmd, resp);
  if (rc) {
    if (rc == -EOPNOTSUPP)
      tprintf_w("ena", "Cannot set host attributes");
    else
      tprintf_e("ena", "Cannot set host attributes");

    adapter->host_info.reset();
  }
}

// Reads the device's attributes and the features the probe needs.
int ena_get_dev_features(struct ena_adapter *adapter,
                         struct ena_dev_features *feat) {
  ena::controller &ctrl = adapter->ctrl;
  ena::admin_queue &admin = adapter->admin;
  admin::get_feat_resp resp;
  int rc;

  rc = admin.get_feature(admin::aq_feature_id::device_attributes, resp);
  if (rc)
    return rc;

  feat->dev_attr = resp.u.dev_attr;
  // The attributes also tell which features the device supports.
  ctrl.set_attributes(resp.u.dev_attr);

  if (ctrl.supports(admin::aq_feature_id::max_queues_ext)) {
    rc = admin.get_feature(admin::aq_feature_id::max_queues_ext, resp,
                           max_queue_ext_version);
    if (rc)
      return rc;

    if (resp.u.max_queue_ext.version != max_queue_ext_version)
      return -EINVAL;

    feat->max_queue_ext = resp.u.max_queue_ext;
  } else {
    rc = admin.get_feature(admin::aq_feature_id::max_queues_num, resp);
    if (rc)
      return rc;

    feat->max_queues = resp.u.max_queue;
  }

  rc = admin.get_feature(admin::aq_feature_id::aenq_config, resp);
  if (rc)
    return rc;

  feat->aenq = resp.u.aenq;

  rc = admin.get_feature(admin::aq_feature_id::stateless_offload_config, resp);
  if (rc)
    return rc;

  feat->offload = resp.u.offload;

  rc = admin.get_feature(admin::aq_feature_id::llq, resp,
                         ena::to_underlying(admin::llq_feature_version::v1));
  if (!rc)
    feat->llq = resp.u.llq;
  else if (rc == -EOPNOTSUPP)
    feat->llq = {};
  else
    return rc;

  return 0;
}

int ena_calc_io_queue_size(struct ena_adapter *adapter,
                           struct ena_dev_features *get_feat_ctx) {
  admin::feature_llq_desc *dev = &get_feat_ctx->llq;
  u32 max_tx_queue_size;
  u32 max_rx_queue_size;

  if (adapter->ctrl.supports(admin::aq_feature_id::max_queues_ext)) {
    admin::queue_ext_feature_fields *max_queue_ext =
        &get_feat_ctx->max_queue_ext.max_queue_ext;
    max_rx_queue_size = std::min<u32>(max_queue_ext->max_rx_cq_depth,
                                      max_queue_ext->max_rx_sq_depth);
    max_tx_queue_size = max_queue_ext->max_tx_cq_depth;
    adapter->max_tx_sgl_size = max_queue_ext->max_per_packet_tx_descs;

    if (adapter->llq) {
      max_tx_queue_size = std::min<u32>(max_tx_queue_size, dev->max_llq_depth);
    } else {
      max_tx_queue_size =
          std::min<u32>(max_tx_queue_size, max_queue_ext->max_tx_sq_depth);
    }
  } else {
    admin::queue_feature_desc *max_queues = &get_feat_ctx->max_queues;
    max_rx_queue_size =
        std::min<u32>(max_queues->max_cq_depth, max_queues->max_sq_depth);
    max_tx_queue_size = max_queues->max_cq_depth;
    adapter->max_tx_sgl_size = max_queues->max_packet_tx_descs;

    if (adapter->llq) {
      max_tx_queue_size = std::min<u32>(max_tx_queue_size, dev->max_llq_depth);
    } else {
      max_tx_queue_size =
          std::min<u32>(max_tx_queue_size, max_queues->max_sq_depth);
    }
  }

  // Round down to the nearest power of 2
  max_rx_queue_size = std::bit_floor(max_rx_queue_size);
  max_tx_queue_size = std::bit_floor(max_tx_queue_size);

  if (adapter->llq) {
    if (dev->max_wide_llq_depth == max_wide_llq_depth_unsupported) {
      // A device without the double-sized memory BAR reports 0: the large
      // LLQ entries take half the queue depth.
      max_tx_queue_size >>= 1;
      tprintf_i(
          "ena",
          "large LLQ policy requires limiting Tx queue size to %u entries",
          max_tx_queue_size);
    } else if (dev->max_wide_llq_depth < max_tx_queue_size) {
      // Not more than the device allows for large LLQ entries.
      max_tx_queue_size = dev->max_wide_llq_depth;
    }
  }

  if (max_rx_queue_size == 0 || max_tx_queue_size == 0) {
    tprintf_e("ena", "Invalid queue size");
    return -EFAULT;
  }

  adapter->max_tx_ring_size = max_tx_queue_size;
  adapter->max_rx_ring_size = max_rx_queue_size;

  tprintf_i("ena", "max ring size: tx %u, rx %u", max_tx_queue_size,
            max_rx_queue_size);
  return 0;
}

int ena_device_init(struct ena_adapter *adapter, pci::bar &regs,
                    struct ena_dev_features *get_feat_ctx) {
  ena::controller &ctrl = adapter->ctrl;
  pci::device *pdev = adapter->pci_dev;
  u32 aenq_groups;
  int rc;
  bool readless_supported;

  // The PCI revision id tells whether the device can read its registers
  // directly or only with the readless mechanism, as in the Linux driver.
  readless_supported =
      !(pdev->get_revision_id() & ena_mmio_disable_reg_read);

  rc = ctrl.init(regs, readless_supported);
  if (rc) {
    tprintf_e("ena", "Failed to init MMIO read less");
    return rc;
  }

  rc = ctrl.reset(regs::reset_reason_types::normal);
  if (rc) {
    tprintf_e("ena", "Cannot reset device");
    goto err_mmio_read_less;
  }

  rc = ctrl.check_version();
  if (rc) {
    tprintf_e("ena", "Device version is too low");
    goto err_mmio_read_less;
  }

  rc = ctrl.read_dma_width();
  if (rc) {
    tprintf_e("ena", "Invalid dma width value %d", rc);
    goto err_mmio_read_less;
  }

  rc = adapter->admin.init(ctrl);
  if (rc) {
    tprintf_e("ena", "Cannot initialize ENA admin queue");
    goto err_mmio_read_less;
  }

  rc = adapter->aenq.init(ctrl);
  if (rc) {
    tprintf_e("ena", "Cannot initialize ENA event queue");
    goto err_admin_init;
  }

  // The admin queue is always polled. This also masks the admin interrupt,
  // which the events share, so they are polled as well (ena::poll_aenq()).
  adapter->admin.mask_irq(true);

  ena_config_host_info(adapter);

  rc = ena_get_dev_features(adapter, get_feat_ctx);
  if (rc) {
    tprintf_e("ena", "Cannot get attribute for ENA device, rc: %d", rc);
    goto err_aenq_init;
  }

  aenq_groups = ena::bit_of(admin::aenq_group::link_change) |
                ena::bit_of(admin::aenq_group::conf_notifications);

  aenq_groups &= get_feat_ctx->aenq.supported_groups;

  adapter->all_aenq_groups = aenq_groups;

  return 0;

err_aenq_init:
  adapter->host_info.reset();
  adapter->aenq.destroy();

err_admin_init:
  adapter->admin.destroy();

err_mmio_read_less:
  ctrl.destroy();

  return rc;
}

// Asks the device for the one LLQ entry layout post_send() writes.
int ena_config_llq(struct ena_adapter *adapter, void *dev_mem_base,
                   const admin::feature_llq_desc *llq) {
  static_assert(ena::llq_entry_size == 256);
  static_assert(ena::llq_descs_before_header == 2);
  admin::set_feat_cmd cmd = {};
  admin::set_feat_resp resp;
  int rc;

  if (!adapter->ctrl.supports(admin::aq_feature_id::llq) || !llq->max_llq_num) {
    tprintf_w("ena", "LLQ is not supported");
    return -EOPNOTSUPP;
  }

  if (dev_mem_base == nullptr) {
    tprintf_e(
        "ena",
        "LLQ is advertised as supported, but device doesn't expose mem bar");
    return -EOPNOTSUPP;
  }

  // The layout of ena_wr.hh. There is no fallback: nothing here could use
  // another layout or a Tx queue in host memory.
  if (!(llq->header_location_ctrl_supported &
        admin::llq_header_location::inline_header) ||
      !(llq->descriptors_stride_ctrl_supported &
        admin::llq_stride_ctrl::multiple_descs_per_entry) ||
      !(llq->entry_size_ctrl_supported &
        admin::llq_ring_entry_size::size_256b) ||
      !(llq->desc_num_before_header_supported &
        admin::llq_num_descs_before_header::descs_2)) {
    tprintf_w("ena",
              "Device lacks the LLQ layout, supported: header location 0x%x, "
              "stride 0x%x, entry size 0x%x, descs before header 0x%x",
              llq->header_location_ctrl_supported,
              llq->descriptors_stride_ctrl_supported,
              llq->entry_size_ctrl_supported,
              llq->desc_num_before_header_supported);
    return -EOPNOTSUPP;
  }

  // The driver provides only the enabled feature values to the device,
  // which in turn, checks if they are supported.
  cmd.aq_common_descriptor.opcode = admin::aq_opcode::set_feature;
  cmd.feat_common.feature_id = admin::aq_feature_id::llq;

  cmd.u.llq.header_location_ctrl_enabled =
      admin::llq_header_location::inline_header;
  cmd.u.llq.entry_size_ctrl_enabled = admin::llq_ring_entry_size::size_256b;
  cmd.u.llq.desc_num_before_header_enabled =
      admin::llq_num_descs_before_header::descs_2;
  cmd.u.llq.descriptors_stride_ctrl_enabled =
      admin::llq_stride_ctrl::multiple_descs_per_entry;

  cmd.u.llq.accel_mode.u.set.enabled_flags =
      ena::bit_of(admin::accel_mode_feat::disable_meta_caching) |
      ena::bit_of(admin::accel_mode_feat::limit_tx_burst);

  rc = adapter->admin.exec(cmd, resp);
  if (rc) {
    tprintf_e("ena", "Failed to set LLQ configurations: %d", rc);
    return rc;
  }

  if (llq->accel_mode.u.get.supported_flags &
      ena::bit_of(admin::accel_mode_feat::limit_tx_burst))
    adapter->max_tx_burst =
        llq->accel_mode.u.get.max_tx_burst_size / ena::llq_entry_size;
  adapter->llq = static_cast<u8 *>(dev_mem_base);

  return 0;
}

u32 ena_calc_max_io_queue_num(struct ena_adapter *adapter,
                              struct ena_dev_features *get_feat_ctx) {
  u32 io_tx_sq_num, io_tx_cq_num, io_rx_num, max_num_io_queues;

  if (adapter->ctrl.supports(admin::aq_feature_id::max_queues_ext)) {
    admin::queue_ext_feature_fields *max_queue_ext =
        &get_feat_ctx->max_queue_ext.max_queue_ext;
    io_rx_num = std::min<u32>(max_queue_ext->max_rx_sq_num,
                              max_queue_ext->max_rx_cq_num);
    io_tx_sq_num = max_queue_ext->max_tx_sq_num;
    io_tx_cq_num = max_queue_ext->max_tx_cq_num;
  } else {
    admin::queue_feature_desc *max_queues = &get_feat_ctx->max_queues;
    io_tx_sq_num = max_queues->max_sq_num;
    io_tx_cq_num = max_queues->max_cq_num;
    io_rx_num = std::min<u32>(io_tx_sq_num, io_tx_cq_num);
  }

  // In case of LLQ use the llq number in the get feature cmd
  if (adapter->llq)
    io_tx_sq_num = get_feat_ctx->llq.max_llq_num;

  max_num_io_queues = std::min<u32>(max_io_queue_pairs, io_rx_num);
  max_num_io_queues = std::min<u32>(max_num_io_queues, io_tx_sq_num);
  max_num_io_queues = std::min<u32>(max_num_io_queues, io_tx_cq_num);

  if (max_num_io_queues == 0)
    tprintf_e("ena", "Number of IO queues cannot not be 0");

  return max_num_io_queues;
}

// Checks that the device has the Tx checksum offloads.
int ena_check_offloads(struct ena_adapter *adapter,
                       admin::feature_offload_desc *offload_desc) {
  const bool l4_full =
      offload_desc->tx & admin::feature_offload_desc::tx_l4_ipv4_csum_full.mask;
  const bool l4_partial =
      offload_desc->tx & admin::feature_offload_desc::tx_l4_ipv4_csum_part.mask;

  // Requests may ask for the offloads, so the device has to provide them.
  if (!(offload_desc->tx & admin::feature_offload_desc::tx_l3_csum_ipv4.mask) ||
      !(l4_full || l4_partial)) {
    tprintf_e("ena", "Device lacks Tx checksum offloads (tx: 0x%x)",
              offload_desc->tx);
    return -ENOTSUP;
  }

  adapter->l4_partial = !l4_full;

  return 0;
}

// Reads the unit of the interrupt delays create_qp() takes.
int ena_init_irq_moderation(struct ena_adapter *adapter) {
  admin::get_feat_resp resp;
  int rc;

  // As Linux' ena_com_init_interrupt_moderation(): a device without the
  // feature is no failure, queue pairs then take no delays.
  rc = adapter->admin.get_feature(admin::aq_feature_id::interrupt_moderation,
                                  resp);
  if (rc == -EOPNOTSUPP) {
    tprintf_i("ena", "No interrupt moderation");
    return 0;
  }
  if (rc) {
    tprintf_e("ena", "Failed to query interrupt moderation, rc: %d", rc);
    return rc;
  }

  adapter->irq_delay_resolution = resp.u.intr_moderation.intr_delay_resolution;
  if (!adapter->irq_delay_resolution) {
    tprintf_e("ena", "Illegal interrupt delay resolution, using %u usec",
              default_irq_delay_resolution);
    adapter->irq_delay_resolution = default_irq_delay_resolution;
  }

  tprintf_i("ena", "Interrupt delay resolution %u usec",
            adapter->irq_delay_resolution);
  return 0;
}

// Sets the MTU to the largest the device takes.
void ena_set_max_mtu(struct ena_adapter *adapter) {
  admin::set_feat_cmd cmd = {};
  int rc;

  // The receive buffers must hold any packet, so the largest one is fixed
  // here once.
  cmd.u.mtu.mtu = adapter->max_mtu;
  rc = adapter->admin.set_feature(admin::aq_feature_id::mtu, cmd);
  if (rc)
    tprintf_w("ena", "Cannot set the MTU to %u, rc: %d", adapter->max_mtu, rc);
  else
    tprintf_i("ena", "MTU %u", adapter->max_mtu);
}

// Maps every BAR of the device.
void ena_map_bars(pci::device *dev) {
  for (int idx = 1; idx <= pci_bar_count; idx++) {
    pci::bar *bar = dev->get_bar(idx);

    if (!bar || !bar->is_mmio() || bar->is_mapped())
      continue;
    // The LLQ takes 64-bit stores that the CPU may merge, the rest are
    // registers.
    bar->map(idx == static_cast<int>(ena_bar::mem) ? mmu::mattr::wc
                                                   : mmu::mattr::uc);
  }
}

// The BAR's virtual address, NULL if the device has none.
void *ena_bar_addr(pci::device *dev, ena_bar which) {
  pci::bar *bar = dev->get_bar(static_cast<int>(which));

  if (!bar || !bar->is_mapped())
    return nullptr;

  return const_cast<void *>(bar->get_mmio());
}

void ena_unmap_bars(pci::device *dev) {
  for (int idx = 1; idx <= pci_bar_count; idx++) {
    pci::bar *bar = dev->get_bar(idx);

    if (bar && bar->is_mapped())
      bar->unmap();
  }
}

// Enables MSI-X for the queue pairs.
int ena_enable_msix(struct ena_adapter *adapter) {
  pci::device *pci_dev = adapter->pci_dev;

  if (!pci_dev->is_msix())
    return -ENOTSUP;

  // MSI-X entry 0 would signal the admin and AENQ queues. The device keeps it
  // masked, so nothing is bound to it.
  adapter->intr = std::make_unique<interrupt_manager>(pci_dev);
  pci_dev->msix_enable();

  return 0;
}

int ena_dev_init(struct ena_adapter *adapter) {
  pci::device *pci_dev = adapter->pci_dev;
  struct ena_dev_features get_feat_ctx;
  void *dev_mem_base;
  int rc;

  // Before msix_enable(), which would map its table BAR with the default.
  ena_map_bars(pci_dev);
  if (!ena_bar_addr(pci_dev, ena_bar::regs)) {
    tprintf_e("ena", "Failed to access the registers BAR");
    return -ENXIO;
  }
  pci::bar &regs = *pci_dev->get_bar(static_cast<int>(ena_bar::regs));

  // The memory BAR may be missing on devices without LLQ.
  dev_mem_base = ena_bar_addr(pci_dev, ena_bar::mem);

  rc = ena_device_init(adapter, regs, &get_feat_ctx);
  if (rc) {
    tprintf_e("ena", "Failed to init ENA device");
    return rc;
  }

  if (ena_config_llq(adapter, dev_mem_base, &get_feat_ctx.llq))
    tprintf_w("ena",
              "No LLQ with %u byte entries, no queue pairs can be created",
              ena::llq_entry_size);
  else
    tprintf_i("ena", "LLQ with %u byte entries, Tx burst limit %u",
              ena::llq_entry_size, adapter->max_tx_burst);

  adapter->max_num_io_queues =
      ena_calc_max_io_queue_num(adapter, &get_feat_ctx);
  rc = ena_calc_io_queue_size(adapter, &get_feat_ctx);
  if (rc != 0 || adapter->max_num_io_queues == 0) {
    rc = -EFAULT;
    goto err_device_destroy;
  }

  rc = ena_check_offloads(adapter, &get_feat_ctx.offload);
  if (rc != 0)
    goto err_device_destroy;

  rc = ena_init_irq_moderation(adapter);
  if (rc != 0)
    goto err_device_destroy;

  adapter->max_mtu = get_feat_ctx.dev_attr.max_mtu;
  ena_set_max_mtu(adapter);

  memcpy(adapter->mac_addr, get_feat_ctx.dev_attr.mac_addr,
         sizeof(adapter->mac_addr));

  rc = ena_enable_msix(adapter);
  if (rc < 0) {
    tprintf_e("ena", "Failed to enable MSI-X");
    goto err_device_destroy;
  }
  adapter->aenq.enable();

  return 0;

err_device_destroy:
  adapter->host_info.reset();
  adapter->aenq.destroy();
  adapter->admin.destroy();
  adapter->ctrl.destroy();
  return rc;
}

struct ena_adapter *ena_probe(pci::device *pci_dev) {
  auto slot = std::ranges::find(ena_adapters, nullptr);
  int rc;

  if (slot == ena_adapters.end()) {
    tprintf_e("ena", "Too many ENA devices");
    return nullptr;
  }

  auto *adapter = aligned_new<ena_adapter>();
  adapter->pci_dev = pci_dev;

  // Bus mastering lets the device DMA and raise MSI-X; a kexec'ing Linux
  // leaves it off.
  pci_dev->set_bus_master(true);

  rc = ena_dev_init(adapter);
  if (rc) {
    tprintf_e("ena", "Cannot initialize device, rc: %d", rc);
    ena_unmap_bars(pci_dev);
    delete adapter;
    return nullptr;
  }

  *slot = adapter;
  return adapter;
}

// Tears down what the probe has set up, after the IO queues were destroyed.
void ena_remove(struct ena_adapter *adapter) {
  // The reset first, as in Linux' ena_destroy_device(): the device lets go of
  // the rings and the host info before they are freed, and stops its events.
  // A failed reset does not stop the teardown.
  adapter->ctrl.reset(regs::reset_reason_types::shutdown);
  adapter->intr.reset();

  adapter->admin.stop();
  adapter->aenq.destroy();
  adapter->admin.destroy();
  adapter->ctrl.destroy();
  adapter->host_info.reset();

  ena_unmap_bars(adapter->pci_dev);
  *std::ranges::find(ena_adapters, adapter) = nullptr;
  delete adapter;
}

} // namespace

namespace ena {

// The kernel's driver interface

hw::hw_driver *driver::probe(hw::hw_device *dev) {
  auto *pci_dev = dynamic_cast<pci::device *>(dev);

  if (!pci_dev || pci_dev->get_vendor_id() != ena_pci_vendor_id ||
      std::ranges::find(ena_pci_device_ids, pci_dev->get_device_id()) ==
          std::end(ena_pci_device_ids))
    return nullptr;

  ena_adapter *adapter = ena_probe(pci_dev);

  return adapter ? aligned_new<driver>(adapter) : nullptr;
}

driver::~driver() { ena_remove(_adapter); }

void driver::dump_config() {
  const u8 *mac = _adapter->mac_addr;
  u8 bus, device, func;

  _adapter->pci_dev->get_bdf(bus, device, func);
  tprintf_i(
      "ena",
      "%02x:%02x.%x mac %02x:%02x:%02x:%02x:%02x:%02x, %u queue pairs, max "
      "MTU %u",
      bus, device, func, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
      _adapter->max_num_io_queues, _adapter->max_mtu);
}

// One-time bring-up of the work request path (ena_wr.hh)

ena_adapter *device(unsigned index) {
  return index < ena_adapters.size() ? ena_adapters[index] : nullptr;
}

// The probe has set up the queue.
int aenq_init(ena_adapter *adapter) {
  const u32 groups = adapter->all_aenq_groups;
  admin::get_feat_resp get_resp;
  admin::set_feat_cmd cmd = {};
  int rc;

  rc = adapter->admin.get_feature(admin::aq_feature_id::aenq_config, get_resp);
  if (!rc && (get_resp.u.aenq.supported_groups & groups) != groups) {
    tprintf_w("ena", "AENQ groups 0x%x are not supported (0x%x)", groups,
              get_resp.u.aenq.supported_groups);
    rc = -EOPNOTSUPP;
  }
  if (!rc) {
    cmd.u.aenq.enabled_groups = groups;
    rc = adapter->admin.set_feature(admin::aq_feature_id::aenq_config, cmd);
  }
  if (rc != 0)
    tprintf_e("ena", "Cannot configure AENQ groups, rc=%d", rc);

  return rc;
}

void poll_aenq(ena_adapter *adapter) {
  // Nothing else handles the events: adapter->link_status only changes here.
  // The event queue takes one caller at a time.
  adapter->aenq.poll([adapter](const admin::aenq_entry &event) {
    ena_handle_aenq_event(adapter, event);
  });
}

// The ring indices are masked with depth - 1.
static bool valid_depth(u16 depth, u32 max_depth) {
  return std::has_single_bit(depth) && depth <= max_depth;
}

// Allocates the ring and creates the queue.
template <completion_desc Cdesc>
static int create_cq(ena_adapter *adapter, u16 depth, u32 msix_entry,
                     cq<Cdesc> &c, volatile u32 **unmask_reg = nullptr) {
  admin::aq_create_cq_cmd cmd = {};
  admin::acq_create_cq_resp_desc resp;
  dma_addr_t ring_addr;
  void *ring;
  int rc;

  ring = dma_alloc(depth * sizeof(Cdesc), cdesc_ring_alignment, &ring_addr);
  if (!ring) {
    tprintf_e("ena", "Cannot allocate a completion ring of %u entries", depth);
    return -ENOMEM;
  }

  cmd.aq_common_descriptor.opcode = admin::aq_opcode::create_cq;
  cmd.cq_caps_1 = admin::aq_create_cq_cmd::interrupt_mode_enabled.mask;
  cmd.cq_caps_2 = admin::aq_create_cq_cmd::cq_entry_size_words.prep(
      sizeof(Cdesc) / sizeof(u32));
  cmd.cq_depth = depth;
  cmd.msix_vector = msix_entry;

  rc = adapter->admin.set_mem_addr(cmd.cq_ba, ring_addr);
  if (!rc)
    rc = adapter->admin.exec(cmd, resp);
  if (rc) {
    tprintf_e("ena", "Failed to create IO CQ, rc: %d", rc);
    dma_free(ring);
    return rc;
  }

  c = {.ring = static_cast<const Cdesc *>(ring),
       .head = {.depth = depth},
       .idx = resp.cq_idx};
  // Only the pair's interrupt needs the unmask register.
  if (unmask_reg)
    *unmask_reg = adapter->ctrl.reg(resp.cq_interrupt_unmask_register_offset);
  return 0;
}

template <completion_desc Cdesc>
static void destroy_cq(ena_adapter *adapter, cq<Cdesc> &c) {
  admin::aq_destroy_cq_cmd cmd = {};
  admin::acq_destroy_cq_resp_desc resp;
  int rc;

  cmd.aq_common_descriptor.opcode = admin::aq_opcode::destroy_cq;
  cmd.cq_idx = c.idx;

  rc = adapter->admin.exec(cmd, resp);
  if (rc && rc != -ENODEV)
    tprintf_e("ena", "Failed to destroy IO CQ, rc: %d", rc);

  dma_free(const_cast<Cdesc *>(c.ring));
  c.ring = nullptr;
}

// Creates a submission queue that completes into CQ `cq_idx`.
static int create_sq(ena_adapter *adapter, admin::sq_direction direction,
                     admin::placement_policy_type placement,
                     dma_addr_t ring_addr, u16 depth, u16 cq_idx,
                     admin::acq_create_sq_resp_desc &resp) {
  admin::aq_create_sq_cmd cmd = {};
  int rc = 0;

  cmd.aq_common_descriptor.opcode = admin::aq_opcode::create_sq;
  cmd.sq_identity = admin::aq_create_sq_cmd::sq_direction.prep(direction);
  cmd.sq_caps_2 = admin::aq_create_sq_cmd::placement_policy.prep(placement) |
                  admin::aq_create_sq_cmd::completion_policy.prep(
                      admin::completion_policy_type::desc);
  cmd.sq_caps_3 = admin::aq_create_sq_cmd::is_physically_contiguous.mask;
  cmd.cq_idx = cq_idx;
  cmd.sq_depth = depth;

  // With host placement the ring is at `ring_addr`, with device placement it
  // is an LLQ.
  if (placement == admin::placement_policy_type::host)
    rc = adapter->admin.set_mem_addr(cmd.sq_ba, ring_addr);
  if (!rc)
    rc = adapter->admin.exec(cmd, resp);
  if (rc)
    tprintf_e("ena", "Failed to create IO SQ, rc: %d", rc);
  return rc;
}

static void destroy_sq(ena_adapter *adapter, admin::sq_direction direction,
                       const sq &q) {
  admin::aq_destroy_sq_cmd cmd = {};
  admin::acq_destroy_sq_resp_desc resp;
  int rc;

  cmd.aq_common_descriptor.opcode = admin::aq_opcode::destroy_sq;
  cmd.sq.sq_identity = admin::sq::sq_direction.prep(direction);
  cmd.sq.sq_idx = q.idx;

  rc = adapter->admin.exec(cmd, resp);
  if (rc && rc != -ENODEV)
    tprintf_e("ena", "Failed to destroy IO SQ, rc: %d", rc);
}

static int create_tx_queue(ena_adapter *adapter, u16 depth, u32 msix_entry,
                           tx_queue &q, send_cq &c, volatile u32 **unmask_reg) {
  admin::acq_create_sq_resp_desc resp;
  const u16 max_burst = adapter->max_tx_burst;
  int rc;

  // post_send() writes the LLQ layout the probe asks for and no other.
  if (!adapter->llq)
    return -EOPNOTSUPP;

  // A send of kMaxSGLLen segments: its tx descs and the meta desc must be
  // within the device's limit, its LLQ entries within one burst.
  if (adapter->max_tx_sgl_size <= send_wr::kMaxSGLLen ||
      (max_burst && max_burst < llq_entries(send_wr::kMaxSGLLen))) {
    tprintf_e("ena",
              "Tx limits too small: %u descs per packet, %u entries per burst",
              adapter->max_tx_sgl_size, max_burst);
    return -EOPNOTSUPP;
  }

  if (!valid_depth(depth, adapter->max_tx_ring_size))
    return -EINVAL;

  rc = create_cq(adapter, depth, msix_entry, c, unmask_reg);
  if (rc)
    return rc;

  // The ring is the device's: the LLQ in the memory BAR.
  rc = create_sq(adapter, admin::sq_direction::tx,
                 admin::placement_policy_type::dev, 0, depth, c.idx, resp);
  if (rc) {
    destroy_cq(adapter, c);
    return rc;
  }

  q = tx_queue{{.db = adapter->ctrl.reg(resp.sq_doorbell_offset),
                .tail = {.depth = depth},
                .idx = resp.sq_idx},
               adapter->llq + resp.llq_descriptors_offset,
               max_burst};
  return 0;
}

static void destroy_tx_queue(ena_adapter *adapter, tx_queue &q, send_cq &c) {
  destroy_sq(adapter, admin::sq_direction::tx, q);
  destroy_cq(adapter, c);
}

static int create_rx_queue(ena_adapter *adapter, u16 depth, u32 msix_entry,
                           rx_queue &q, recv_cq &c) {
  admin::acq_create_sq_resp_desc resp;
  dma_addr_t ring_addr;
  void *ring;
  int rc;

  if (!valid_depth(depth, adapter->max_rx_ring_size))
    return -EINVAL;

  ring =
      dma_alloc(depth * sizeof(eth_io::rx_desc), cache_line_size, &ring_addr);
  if (!ring) {
    tprintf_e("ena", "Cannot allocate an Rx ring of %u entries", depth);
    return -ENOMEM;
  }

  rc = create_cq(adapter, depth, msix_entry, c);
  if (rc)
    goto err_free_ring;

  rc = create_sq(adapter, admin::sq_direction::rx,
                 admin::placement_policy_type::host, ring_addr, depth, c.idx,
                 resp);
  if (rc)
    goto err_destroy_cq;

  q = rx_queue{{.db = adapter->ctrl.reg(resp.sq_doorbell_offset),
                .tail = {.depth = depth},
                .idx = resp.sq_idx},
               static_cast<eth_io::rx_desc *>(ring)};
  return 0;

err_destroy_cq:
  destroy_cq(adapter, c);
err_free_ring:
  dma_free(ring);
  return rc;
}

static void destroy_rx_queue(ena_adapter *adapter, rx_queue &q, recv_cq &c) {
  destroy_sq(adapter, admin::sq_direction::rx, q);
  destroy_cq(adapter, c);
  dma_free(q.ring);
  q.ring = nullptr;
}

// Binds the pair's MSI-X entry to a vector.
static int request_io_irq(ena_adapter *adapter, u16 index, sched::cpu *cpu,
                          msix_vector *&vector) {
  const unsigned entry = ENA_IO_IRQ_IDX(index);

  if (entry >= adapter->pci_dev->msix_get_num_entries()) {
    tprintf_e("ena", "No MSI-X entry for queue pair %u", index);
    return -ENOSPC;
  }
  if (cpu && cpu->arch.apic_id > max_msix_apic_id) {
    tprintf_e("ena", "MSI-X cannot reach CPU %u, APIC ID %u", cpu->id,
              cpu->arch.apic_id);
    return -EOPNOTSUPP;
  }

  const auto vectors = adapter->intr->request_vectors(1);
  if (vectors.empty())
    return -ENOSPC;

  if (!adapter->intr->setup_entry(entry, vectors.front())) {
    adapter->intr->free_vectors(vectors);
    return -EIO;
  }
  // The entry may only be written while it is masked. Without a CPU the
  // kernel's default stays, on x64 the CPU with APIC ID 0.
  if (cpu)
    vectors.front()->set_affinity(cpu);

  // The entry stays masked and the vector has no handler yet.
  vector = vectors.front();
  return 0;
}

// An error and a delay in the device's units of `resolution` microseconds.
static constexpr std::pair<int, u32>
irq_delay_units(std::chrono::microseconds delay, u16 resolution,
                const field<u32> &reg_field) {
  // No delay asks nothing of the device.
  if (delay == delay.zero())
    return {0, 0};
  if (delay < delay.zero())
    return {-EINVAL, 0};
  // The device has no interrupt moderation.
  if (!resolution)
    return {-EOPNOTSUPP, 0};

  // Rounded down as in Linux'
  // ena_com_update_nonadaptive_moderation_interval(): a delay below the
  // resolution is none. Linux' ena_com_update_intr_reg() masks off what does
  // not fit the register field, here that is an error.
  const u64 units = u64(delay.count()) / resolution;
  if (units > reg_field.mask >> reg_field.shift)
    return {-EINVAL, 0};

  return {0, u32(units)};
}

int create_qp(ena_adapter *adapter, u16 index, const qp_attr &attr, qp &q) {
  u32 msix_entry = msix_entry_none;
  volatile u32 *unmask_reg;
  u32 rx_delay = 0;
  u32 tx_delay = 0;
  int rc;

  // `index` selects the pair's MSI-X entry, so no two live pairs share one.
  // The driver keeps no table of the pairs: `q` holds all of their state.
  if (index >= adapter->max_num_io_queues)
    return -EINVAL;

  q.irq = nullptr;
  if (attr.irq) {
    const u16 resolution = adapter->irq_delay_resolution;

    const auto [rx_rc, rx_units] = irq_delay_units(
        attr.rx_irq_delay, resolution, eth_io::intr_reg::rx_intr_delay);
    const auto [tx_rc, tx_units] = irq_delay_units(
        attr.tx_irq_delay, resolution, eth_io::intr_reg::tx_intr_delay);

    if (rx_rc || tx_rc) {
      rc = rx_rc ? rx_rc : tx_rc;
      tprintf_e("ena", "Refused interrupt delays rx %lld tx %lld usec, rc: %d",
                static_cast<long long>(attr.rx_irq_delay.count()),
                static_cast<long long>(attr.tx_irq_delay.count()), rc);
      return rc;
    }
    rx_delay = rx_units;
    tx_delay = tx_units;

    rc = request_io_irq(adapter, index, attr.irq_cpu, q.irq);
    if (rc)
      return rc;
    msix_entry = ENA_IO_IRQ_IDX(index);
  } else if (attr.rx_irq_delay != attr.rx_irq_delay.zero() ||
             attr.tx_irq_delay != attr.tx_irq_delay.zero()) {
    // A polled pair has no interrupt to hold back.
    tprintf_e("ena", "Interrupt delays on a queue pair without an interrupt");
    return -EINVAL;
  }

  // As in Linux' ena_unmask_interrupt(), the Tx CQ reaches the vector.
  rc = create_tx_queue(adapter, attr.tx_depth, msix_entry, q.tx, q.tx_cq,
                       &unmask_reg);
  if (rc)
    goto err_free_irq;

  rc = create_rx_queue(adapter, attr.rx_depth, msix_entry, q.rx, q.rx_cq);
  if (rc)
    goto err_destroy_tx;

  // The pair is complete, so the handler may run from here on.
  if (q.irq) {
    const qp_irq irq{attr.irq, attr.irq_ctx, unmask_reg,
                     irq_unmask_value(rx_delay, tx_delay, irq_delays::keep)};

    adapter->intr->assign_isr(q.irq, irq);
    // The first unmask gives the device the delays, the handler's unmasks
    // keep them. Linux' ena_unmask_interrupt() marks the delays as updated
    // only after a change, its first unmask does not.
    irq.unmask(adapter->irq_delay_resolution ? irq_delays::update
                                             : irq_delays::keep);
    q.irq->msix_unmask_entries();
  }
  return 0;

err_destroy_tx:
  destroy_tx_queue(adapter, q.tx, q.tx_cq);
err_free_irq:
  if (q.irq) {
    adapter->intr->free_vectors({q.irq});
    q.irq = nullptr;
  }
  return rc;
}

void destroy_qp(ena_adapter *adapter, qp &q) {
  // The handler uses the queues and unmasks, so it is stopped first.
  // Interrupts are handled inside an RCU read section.
  if (q.irq) {
    q.irq->msix_mask_entries();
    osv::rcu_synchronize();
  }

  destroy_tx_queue(adapter, q.tx, q.tx_cq);
  destroy_rx_queue(adapter, q.rx, q.rx_cq);

  if (q.irq) {
    adapter->intr->free_vectors({q.irq});
    q.irq = nullptr;
  }
}

// Selects Toeplitz with ena_rss_key and init value 0.
static int rss_set_hash_function(admin_queue &admin) {
  admin::get_feat_resp get_resp;
  admin::set_feat_cmd cmd = {};
  int rc;

  rc = admin.get_feature(admin::aq_feature_id::rss_hash_function, get_resp);
  if (rc)
    return rc;
  if (!(get_resp.u.flow_hash_func.supported_func &
        bit_of(admin::hash_functions::toeplitz)))
    return -EOPNOTSUPP;

  ctrl_buf<admin::feature_rss_flow_hash_control> key;
  if (!key.virt)
    return -ENOMEM;

  // The device stores the key as an array of 32-bit parts.
  key.virt->key_parts = std::size(key.virt->key);
  memcpy(key.virt->key, ena_rss_key.data(), ena_rss_key.size());

  cmd.u.flow_hash_func.selected_func = bit_of(admin::hash_functions::toeplitz);

  return admin.set_feature(admin::aq_feature_id::rss_hash_function, cmd,
                           key.phys, key.bytes);
}

// Selects rss_hash_inputs.
static int rss_set_hash_fields(admin_queue &admin) {
  admin::get_feat_resp get_resp;
  admin::set_feat_cmd cmd = {};
  int rc;

  ctrl_buf<admin::feature_rss_hash_control> ctrl;
  if (!ctrl.virt)
    return -ENOMEM;

  rc = admin.get_feature(admin::aq_feature_id::rss_hash_input, get_resp, 0,
                         ctrl.phys, ctrl.bytes);
  if (rc)
    return rc;

  // The protocols not named here keep the device's selection.
  for (const auto &[proto, fields] : rss_hash_inputs) {
    const u16 supported =
        ctrl.virt->supported_fields[to_underlying(proto)].fields;

    if ((supported & fields) != fields) {
      tprintf_w("ena",
                "RSS hash fields 0x%x of protocol %d are not supported (0x%x)",
                fields, to_underlying(proto), supported);
      return -EOPNOTSUPP;
    }
    ctrl.virt->selected_fields[to_underlying(proto)].fields = fields;
  }

  cmd.u.flow_hash_input.enabled_input_sort =
      admin::feature_rss_flow_hash_input::l3_sort.mask |
      admin::feature_rss_flow_hash_input::l4_sort.mask;

  return admin.set_feature(admin::aq_feature_id::rss_hash_input, cmd, ctrl.phys,
                           ctrl.bytes);
}

// Fills the device's indirection table round-robin over the Rx queues.
static int rss_set_table(admin_queue &admin,
                         std::span<const rx_queue *const> rx_queues) {
  admin::get_feat_resp get_resp;
  admin::set_feat_cmd cmd = {};
  int rc;

  rc = admin.get_feature(admin::aq_feature_id::rss_indirection_table_config,
                         get_resp);
  if (rc)
    return rc;

  const u16 log_size = get_resp.u.ind_table.max_size;
  if (log_size > max_rss_table_log_size) {
    tprintf_e("ena", "Indirection table size is too large: log size %u",
              log_size);
    return -EINVAL;
  }

  const size_t entries = size_t{1} << log_size;
  ctrl_buf<admin::rss_ind_table_entry> table(entries);
  if (!table.virt)
    return -ENOMEM;

  // The queues are those of created pairs: the device has given each its
  // index.
  for (size_t i = 0; i < entries; i++)
    table.virt[i].cq_idx = rx_queues[i % rx_queues.size()]->idx;

  cmd.u.ind_table.size = log_size;
  cmd.u.ind_table.inline_index = rss_no_inline_entry;

  return admin.set_feature(admin::aq_feature_id::rss_indirection_table_config,
                           cmd, table.phys, table.bytes);
}

int rss_init(ena_adapter *adapter, std::span<const rx_queue *const> rx_queues) {
  admin_queue &admin = adapter->admin;
  int rc;

  if (rx_queues.empty())
    return -EINVAL;

  rc = rss_set_hash_function(admin);
  if (rc == -EOPNOTSUPP) {
    tprintf_w(
        "ena",
        "Setting the RSS hash function is not supported. Using the device "
        "defaults");
  } else if (rc != 0) {
    tprintf_e("ena", "Failed to set RSS hash function in the device, rc: %d",
              rc);
    return rc;
  }

  rc = rss_set_hash_fields(admin);
  if (rc == -EOPNOTSUPP) {
    tprintf_w(
        "ena",
        "Setting RSS hash fields is not supported. Using the device defaults");
  } else if (rc != 0) {
    tprintf_e("ena", "Failed to set RSS hash fields, rc: %d", rc);
    return rc;
  }

  rc = rss_set_table(admin, rx_queues);
  if (rc != 0)
    tprintf_e("ena", "Failed to set indirection table in the device, rc: %d",
              rc);

  return rc;
}

int get_basic_stats(ena_adapter *adapter, basic_stats &stats) {
  constexpr auto merge = [](u32 high, u32 low) {
    return (u64(high) << 32) | low;
  };
  admin::aq_get_stats_cmd cmd = {};
  admin::acq_get_stats_resp resp;
  int rc;

  cmd.aq_common_descriptor.opcode = admin::aq_opcode::get_stats;
  cmd.type = admin::get_stats_type::basic;

  rc = adapter->admin.exec(cmd, resp);
  if (rc)
    return rc;

  const admin::basic_stats &raw = resp.u.basic_stats;

  stats = {
      .rx_pkts = merge(raw.rx_pkts_high, raw.rx_pkts_low),
      .rx_bytes = merge(raw.rx_bytes_high, raw.rx_bytes_low),
      .tx_pkts = merge(raw.tx_pkts_high, raw.tx_pkts_low),
      .tx_bytes = merge(raw.tx_bytes_high, raw.tx_bytes_low),
      .rx_drops = merge(raw.rx_drops_high, raw.rx_drops_low),
      .rx_overruns = merge(raw.rx_overruns_high, raw.rx_overruns_low),
      .tx_drops = merge(raw.tx_drops_high, raw.tx_drops_low),
  };
  return 0;
}

} // namespace ena
