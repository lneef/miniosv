/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2015-2020 Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <limits>

#include <osv/aligned_new.hh>
#include <osv/debug.h>
#include <osv/rcu.hh>

#include "ena.hh"

#define ena_i(...) tprintf_i("ena", __VA_ARGS__)
#define ena_w(...) tprintf_w("ena", __VA_ARGS__)
#define ena_e(...) tprintf_e("ena", __VA_ARGS__)

namespace {

/* The version of the DPDK driver this one is derived from. */
constexpr u32 drv_module_ver_major = 2;
constexpr u32 drv_module_ver_minor = 11;
constexpr u32 drv_module_ver_subminor = 0;

constexpr const char *ena_host_version = "MiniOSv";

/* max_wide_llq_depth of a device without the double-sized memory BAR. */
constexpr u32 max_wide_llq_depth_unsupported = 0;

/* What a queue without an interrupt gets as its MSI-X entry, as in the DPDK
 * driver.
 */
constexpr u32 msix_entry_none = std::numeric_limits<u32>::max();

/* apic_driver::compose_msix() takes the destination as u8. */
constexpr u32 max_msix_apic_id = std::numeric_limits<u8>::max();

constinit std::array<ena_adapter *, 32> ena_adapters{};

/* Microsoft RSS verification key. The ENA HW interprets the key in reverse
 * byte order.
 */
constexpr auto ena_rss_key = [] {
  std::array<u8, ENA_HASH_KEY_SIZE> key = {
      0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67,
      0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0, 0xd0, 0xca, 0x2b, 0xcb,
      0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3, 0x80, 0x30,
      0xf2, 0x0c, 0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
  };

  std::ranges::reverse(key);
  return key;
}();

/******************************************************************************
 ******************************** AENQ Handlers *******************************
 *****************************************************************************/
void ena_update_on_link_change(void *adapter_data,
                               struct ena_admin_aenq_entry *aenq_e) {
  auto *adapter = static_cast<ena_adapter *>(adapter_data);
  auto *aenq_link_desc =
      reinterpret_cast<ena_admin_aenq_link_change_desc *>(aenq_e);

  adapter->link_status =
      aenq_link_desc->flags & ENA_ADMIN_AENQ_LINK_CHANGE_DESC_LINK_STATUS_MASK;
}

void ena_suboptimal_configuration(void *adapter_data,
                                  struct ena_admin_aenq_entry *aenq_e) {
  auto *desc =
      reinterpret_cast<ena_admin_aenq_conf_notifications_desc *>(aenq_e);

  for (u64 bitmap = desc->notifications_bitmap; bitmap; bitmap &= bitmap - 1)
    ena_w("Sub-optimal configuration notification code: %d",
          std::countr_zero(bitmap) + 1);
}

/* Called for an unknown event group or one without a handler. */
void unimplemented_aenq_handler(void *data,
                                struct ena_admin_aenq_entry *aenq_e) {
  ena_e("Unknown event was received or event with unimplemented handler");
}

constinit ena_aenq_handlers aenq_handlers = [] {
  ena_aenq_handlers table{};

  table.handlers[ENA_ADMIN_LINK_CHANGE] = ena_update_on_link_change;
  table.handlers[ENA_ADMIN_CONF_NOTIFICATIONS] = ena_suboptimal_configuration;
  table.unimplemented_handler = unimplemented_aenq_handler;
  return table;
}();

void ena_config_host_info(struct ena_com_dev *ena_dev) {
  struct ena_admin_host_info *host_info;
  int rc;

  /* Allocate only the host info */
  rc = ena_com_allocate_host_info(ena_dev);
  if (rc) {
    ena_e("Cannot allocate host info");
    return;
  }

  host_info = ena_dev->host_attr.host_info;

  host_info->os_type = ENA_ADMIN_OS_DPDK;
  strlcpy((char *)host_info->kernel_ver_str, ena_host_version,
          sizeof(host_info->kernel_ver_str));
  strlcpy((char *)host_info->os_dist_str, ena_host_version,
          sizeof(host_info->os_dist_str));
  host_info->driver_version =
      drv_module_ver_major |
      (drv_module_ver_minor << ENA_ADMIN_HOST_INFO_MINOR_SHIFT) |
      (drv_module_ver_subminor << ENA_ADMIN_HOST_INFO_SUB_MINOR_SHIFT);
  host_info->num_cpus = sched::cpus.size();

  host_info->driver_supported_features =
      ENA_ADMIN_HOST_INFO_RX_OFFSET_MASK |
      ENA_ADMIN_HOST_INFO_RSS_CONFIGURABLE_FUNCTION_KEY_MASK;

  rc = ena_com_set_host_attributes(ena_dev);
  if (rc) {
    if (rc == ENA_COM_UNSUPPORTED)
      ena_w("Cannot set host attributes");
    else
      ena_e("Cannot set host attributes");

    ena_com_delete_host_info(ena_dev);
  }
}

int ena_calc_io_queue_size(struct ena_adapter *adapter,
                           struct ena_com_dev_get_features_ctx *get_feat_ctx) {
  struct ena_admin_feature_llq_desc *dev = &get_feat_ctx->llq;
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
  u32 max_tx_queue_size;
  u32 max_rx_queue_size;

  if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
    struct ena_admin_queue_ext_feature_fields *max_queue_ext =
        &get_feat_ctx->max_queue_ext.max_queue_ext;
    max_rx_queue_size = std::min<u32>(max_queue_ext->max_rx_cq_depth,
                                      max_queue_ext->max_rx_sq_depth);
    max_tx_queue_size = max_queue_ext->max_tx_cq_depth;
    adapter->max_tx_sgl_size = max_queue_ext->max_per_packet_tx_descs;

    if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_DEV) {
      max_tx_queue_size = std::min<u32>(max_tx_queue_size, dev->max_llq_depth);
    } else {
      max_tx_queue_size =
          std::min<u32>(max_tx_queue_size, max_queue_ext->max_tx_sq_depth);
    }
  } else {
    struct ena_admin_queue_feature_desc *max_queues = &get_feat_ctx->max_queues;
    max_rx_queue_size =
        std::min<u32>(max_queues->max_cq_depth, max_queues->max_sq_depth);
    max_tx_queue_size = max_queues->max_cq_depth;
    adapter->max_tx_sgl_size = max_queues->max_packet_tx_descs;

    if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_DEV) {
      max_tx_queue_size = std::min<u32>(max_tx_queue_size, dev->max_llq_depth);
    } else {
      max_tx_queue_size =
          std::min<u32>(max_tx_queue_size, max_queues->max_sq_depth);
    }
  }

  /* Round down to the nearest power of 2 */
  max_rx_queue_size = std::bit_floor(max_rx_queue_size);
  max_tx_queue_size = std::bit_floor(max_tx_queue_size);

  if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_DEV &&
      ena_dev->llq_info.desc_list_entry_size == ena::llq_entry_size) {
    if (dev->max_wide_llq_depth == max_wide_llq_depth_unsupported) {
      /* Devices that do not support the double-sized ENA memory BAR will
       * report max_wide_llq_depth as 0. In such case, driver halves the
       * queue depth when working in large llq policy.
       */
      max_tx_queue_size >>= 1;
      ena_i("large LLQ policy requires limiting Tx queue size to %u entries",
            max_tx_queue_size);
    } else if (dev->max_wide_llq_depth < max_tx_queue_size) {
      /* In case the queue depth that the driver calculated exceeds
       * the maximal value that the device allows, it will be limited
       * to that maximal value
       */
      max_tx_queue_size = dev->max_wide_llq_depth;
    }
  }

  if (unlikely(max_rx_queue_size == 0 || max_tx_queue_size == 0)) {
    ena_e("Invalid queue size");
    return -EFAULT;
  }

  adapter->max_tx_ring_size = max_tx_queue_size;
  adapter->max_rx_ring_size = max_rx_queue_size;

  ena_i("max ring size: tx %u, rx %u", max_tx_queue_size, max_rx_queue_size);
  return 0;
}

int ena_device_init(struct ena_adapter *adapter,
                    struct ena_com_dev_get_features_ctx *get_feat_ctx) {
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
  pci::device *pdev = adapter->pci_dev;
  u32 aenq_groups;
  int dma_width, rc;
  bool readless_supported;

  /* Initialize mmio registers */
  rc = ena_com_mmio_reg_read_request_init(ena_dev);
  if (rc) {
    ena_e("Failed to init MMIO read less");
    return rc;
  }

  /* The PCIe configuration space revision id indicate if mmio reg
   * read is disabled.
   */
  const u32 class_id = (u32(pdev->get_base_class_code()) << 16) |
                       (u32(pdev->get_sub_class_code()) << 8) |
                       pdev->get_programming_interface();
  readless_supported = !(class_id & ena_mmio_disable_reg_read);
  ena_com_set_mmio_read_mode(ena_dev, readless_supported);

  /* reset device */
  rc = ena_com_dev_reset(ena_dev, ENA_REGS_RESET_NORMAL);
  if (rc) {
    ena_e("Cannot reset device");
    goto err_mmio_read_less;
  }

  /* check FW version */
  rc = ena_com_validate_version(ena_dev);
  if (rc) {
    ena_e("Device version is too low");
    goto err_mmio_read_less;
  }

  dma_width = ena_com_get_dma_width(ena_dev);
  if (unlikely(dma_width < 0)) {
    ena_e("Invalid dma width value %d", dma_width);
    rc = dma_width;
    goto err_mmio_read_less;
  }

  /* ENA device administration layer init */
  rc = ena_com_admin_init(ena_dev, &aenq_handlers);
  if (rc) {
    ena_e("Cannot initialize ENA admin queue");
    goto err_mmio_read_less;
  }

  /* The admin queue is polled until the control path interrupt is set
   * up.
   */
  ena_com_set_admin_polling_mode(ena_dev, true);

  ena_config_host_info(ena_dev);

  /* Get Device Attributes and features */
  rc = ena_com_get_dev_attr_feat(ena_dev, get_feat_ctx);
  if (rc) {
    ena_e("Cannot get attribute for ENA device, rc: %d", rc);
    goto err_admin_init;
  }

  aenq_groups = BIT(ENA_ADMIN_LINK_CHANGE) | BIT(ENA_ADMIN_CONF_NOTIFICATIONS);

  aenq_groups &= get_feat_ctx->aenq.supported_groups;

  adapter->all_aenq_groups = aenq_groups;

  return 0;

err_admin_init:
  ena_com_delete_host_info(ena_dev);
  ena_com_admin_destroy(ena_dev);

err_mmio_read_less:
  ena_com_mmio_reg_read_request_destroy(ena_dev);

  return rc;
}

/* Serves the admin completions and the events. Runs in the control path
 * thread.
 */
void ena_control_path_handler(struct ena_adapter *adapter) {
  struct ena_com_dev *ena_dev = &adapter->ena_dev;

  ena_com_admin_q_comp_intr_handler(ena_dev);
  ena_com_aenq_intr_handler(ena_dev, adapter);
}

void ena_control_path_thread(struct ena_adapter *adapter) {
  while (true) {
    sched::thread::wait_until([adapter] {
      return adapter->ctrl_pending.load(std::memory_order_acquire) ||
             adapter->closed.load(std::memory_order_acquire);
    });
    if (adapter->closed.load(std::memory_order_acquire))
      break;
    adapter->ctrl_pending.store(false, std::memory_order_release);
    ena_control_path_handler(adapter);
  }
}

/* The Tx path writes large LLQ entries only (ena::llq_entry_size). */
void set_default_llq_configurations(struct ena_llq_configurations *llq_config,
                                    struct ena_admin_feature_llq_desc *llq) {
  llq_config->llq_header_location = ENA_ADMIN_INLINE_HEADER;
  llq_config->llq_stride_ctrl = ENA_ADMIN_MULTIPLE_DESCS_PER_ENTRY;
  llq_config->llq_num_decs_before_header =
      ENA_ADMIN_LLQ_NUM_DESCS_BEFORE_HEADER_2;

  if (llq->entry_size_ctrl_supported & ENA_ADMIN_LIST_ENTRY_SIZE_256B) {
    llq_config->llq_ring_entry_size = ENA_ADMIN_LIST_ENTRY_SIZE_256B;
    llq_config->llq_ring_entry_size_value = 256;
  } else {
    ena_w("Device lacks large LLQ entries, no Tx queues can be created");
    llq_config->llq_ring_entry_size = ENA_ADMIN_LIST_ENTRY_SIZE_128B;
    llq_config->llq_ring_entry_size_value = 128;
  }
}

int ena_set_queues_placement_policy(
    struct ena_com_dev *ena_dev, void *dev_mem_base,
    struct ena_admin_feature_llq_desc *llq,
    struct ena_llq_configurations *llq_default_configurations) {
  int rc;

  if (!(ena_dev->supported_features & BIT(ENA_ADMIN_LLQ))) {
    ena_i("LLQ is not supported. Fallback to host mode policy.");
    ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
    return 0;
  }

  if (dev_mem_base == nullptr) {
    ena_e("LLQ is advertised as supported, but device doesn't expose mem bar");
    ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
    return 0;
  }

  rc = ena_com_config_dev_mode(ena_dev, llq, llq_default_configurations);
  if (unlikely(rc)) {
    ena_w("Failed to config dev mode. Fallback to host mode policy.");
    ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
    return 0;
  }

  /* Nothing to config, exit */
  if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_HOST)
    return 0;

  ena_dev->mem_bar = dev_mem_base;

  return 0;
}

u32 ena_calc_max_io_queue_num(
    struct ena_com_dev *ena_dev,
    struct ena_com_dev_get_features_ctx *get_feat_ctx) {
  u32 io_tx_sq_num, io_tx_cq_num, io_rx_num, max_num_io_queues;

  /* Regular queues capabilities */
  if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
    struct ena_admin_queue_ext_feature_fields *max_queue_ext =
        &get_feat_ctx->max_queue_ext.max_queue_ext;
    io_rx_num = std::min<u32>(max_queue_ext->max_rx_sq_num,
                              max_queue_ext->max_rx_cq_num);
    io_tx_sq_num = max_queue_ext->max_tx_sq_num;
    io_tx_cq_num = max_queue_ext->max_tx_cq_num;
  } else {
    struct ena_admin_queue_feature_desc *max_queues = &get_feat_ctx->max_queues;
    io_tx_sq_num = max_queues->max_sq_num;
    io_tx_cq_num = max_queues->max_cq_num;
    io_rx_num = std::min<u32>(io_tx_sq_num, io_tx_cq_num);
  }

  /* In case of LLQ use the llq number in the get feature cmd */
  if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_DEV)
    io_tx_sq_num = get_feat_ctx->llq.max_llq_num;

  max_num_io_queues = std::min<u32>(ENA_MAX_NUM_IO_QUEUES, io_rx_num);
  max_num_io_queues = std::min<u32>(max_num_io_queues, io_tx_sq_num);
  max_num_io_queues = std::min<u32>(max_num_io_queues, io_tx_cq_num);

  if (unlikely(max_num_io_queues == 0))
    ena_e("Number of IO queues cannot not be 0");

  return max_num_io_queues;
}

/* Requests may ask for the checksum offloads, so the device has to provide
 * them.
 */
int ena_check_offloads(struct ena_adapter *adapter,
                       struct ena_admin_feature_offload_desc *offload_desc) {
  const bool l4_full = offload_desc->tx &
                       ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L4_IPV4_CSUM_FULL_MASK;
  const bool l4_partial =
      offload_desc->tx &
      ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L4_IPV4_CSUM_PART_MASK;

  if (!(offload_desc->tx &
        ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L3_CSUM_IPV4_MASK) ||
      !(l4_full || l4_partial)) {
    ena_e("Device lacks Tx checksum offloads (tx: 0x%x)", offload_desc->tx);
    return -ENOTSUP;
  }

  adapter->l4_partial = !l4_full;

  return 0;
}

/* Called once by the probe. */
int ena_rss_hash_set(struct ena_com_dev *ena_dev) {
  int rc;

  rc = ena_com_fill_hash_function(ena_dev, ENA_ADMIN_TOEPLITZ,
                                  ena_rss_key.data(), ena_rss_key.size(), 0);
  if (rc == ENA_COM_UNSUPPORTED) {
    ena_w("Setting the RSS hash function is not supported. Using the device "
          "defaults");
  } else if (rc != 0) {
    ena_e("Failed to set RSS hash function in the device");
    return rc;
  }

  rc = ena_com_set_default_hash_ctrl(ena_dev);
  if (rc == ENA_COM_UNSUPPORTED) {
    ena_w(
        "Setting RSS hash fields is not supported. Using the device defaults");
  } else if (rc != 0) {
    ena_e("Failed to set RSS hash fields");
    return rc;
  }

  return 0;
}

/* The receive buffers must hold any packet, so the largest one is fixed here
 * once.
 */
void ena_set_max_mtu(struct ena_adapter *adapter) {
  int rc = ena_com_set_dev_mtu(&adapter->ena_dev, adapter->max_mtu);

  if (rc)
    ena_w("Cannot set the MTU to %u, rc: %d", adapter->max_mtu, rc);
  else
    ena_i("MTU %u", adapter->max_mtu);
}

/* The BAR's virtual address, NULL if the device has none. */
void *ena_map_bar(pci::device *dev, ena_bar which, bool write_combining) {
  pci::bar *bar = dev->get_bar(static_cast<int>(which));

  if (!bar || !bar->is_mmio())
    return nullptr;
  if (!bar->is_mapped()) {
    if (write_combining)
      bar->map_wc();
    else
      bar->map();
  }

  return const_cast<void *>(bar->get_mmio());
}

void ena_unmap_bars(pci::device *dev) {
  for (ena_bar which : {ena_bar::regs, ena_bar::mem}) {
    pci::bar *bar = dev->get_bar(static_cast<int>(which));

    if (bar && bar->is_mapped())
      bar->unmap();
  }
}

/* MSI-X vector 0 signals the admin and AENQ queues. Its handler runs in
 * interrupt context and does nothing but wake the control path thread.
 */
int ena_request_ctrl_intr(struct ena_adapter *adapter) {
  pci::device *pci_dev = adapter->pci_dev;

  if (!pci_dev->is_msix())
    return -ENOTSUP;

  adapter->ctrl_thread.reset(
      sched::thread::make([adapter] { ena_control_path_thread(adapter); },
                          sched::thread::attr().name("ena-ctrl")));
  adapter->ctrl_thread->start();

  adapter->intr = std::make_unique<interrupt_manager>(pci_dev);
  if (!adapter->intr->easy_register({{
          ena_ctrl_msix_entry,
          [adapter] {
            adapter->ctrl_pending.store(true, std::memory_order_release);
          },
          adapter->ctrl_thread.get(),
      }})) {
    adapter->intr.reset();
    return -EIO;
  }

  return 0;
}

void ena_release_ctrl_intr(struct ena_adapter *adapter) {
  if (adapter->intr) {
    adapter->intr->easy_unregister();
    adapter->intr.reset();
  }
  if (adapter->ctrl_thread) {
    adapter->closed.store(true, std::memory_order_release);
    adapter->ctrl_thread->wake();
    adapter->ctrl_thread->join();
    adapter->ctrl_thread.reset();
  }
}

int ena_dev_init(struct ena_adapter *adapter) {
  pci::device *pci_dev = adapter->pci_dev;
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
  struct ena_com_dev_get_features_ctx get_feat_ctx;
  struct ena_llq_configurations llq_config;
  void *regs, *dev_mem_base;
  int rc;

  regs = ena_map_bar(pci_dev, ena_bar::regs, false);
  if (!regs) {
    ena_e("Failed to access the registers BAR");
    return -ENXIO;
  }
  ena_dev->reg_bar = static_cast<u8 *>(regs);
  ena_dev->net_device = adapter;

  /* The LLQ is written with 64-bit stores that the CPU may merge. The
   * memory BAR may be missing on devices without LLQ.
   */
  dev_mem_base = ena_map_bar(pci_dev, ena_bar::mem, true);

  /* device specific initialization routine */
  rc = ena_device_init(adapter, &get_feat_ctx);
  if (rc) {
    ena_e("Failed to init ENA device");
    return rc;
  }

  set_default_llq_configurations(&llq_config, &get_feat_ctx.llq);
  rc = ena_set_queues_placement_policy(ena_dev, dev_mem_base, &get_feat_ctx.llq,
                                       &llq_config);
  if (unlikely(rc)) {
    ena_e("Failed to set placement policy");
    goto err_device_destroy;
  }

  if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_HOST)
    ena_w("Placement policy: Regular, no Tx queues can be created");
  else
    ena_i("Placement policy: Low latency, LLQ entry size %uB",
          ena_dev->llq_info.desc_list_entry_size);

  adapter->max_num_io_queues =
      ena_calc_max_io_queue_num(ena_dev, &get_feat_ctx);
  rc = ena_calc_io_queue_size(adapter, &get_feat_ctx);
  if (unlikely(rc != 0 || adapter->max_num_io_queues == 0)) {
    rc = -EFAULT;
    goto err_device_destroy;
  }

  rc = ena_check_offloads(adapter, &get_feat_ctx.offload);
  if (rc != 0)
    goto err_device_destroy;

  adapter->max_mtu = get_feat_ctx.dev_attr.max_mtu;
  ena_set_max_mtu(adapter);

  memcpy(adapter->mac_addr, get_feat_ctx.dev_attr.mac_addr,
         sizeof(adapter->mac_addr));

  rc = ena_com_rss_init(ena_dev);
  if (unlikely(rc != 0)) {
    ena_e("Failed to initialize RSS in ENA device");
    goto err_device_destroy;
  }

  rc = ena_rss_hash_set(ena_dev);
  if (unlikely(rc != 0))
    goto err_rss_destroy;

  rc = ena_request_ctrl_intr(adapter);
  if (unlikely(rc < 0)) {
    ena_e("Failed to register control path interrupt");
    goto err_ctrl_intr;
  }
  ena_com_set_admin_polling_mode(ena_dev, false);
  ena_com_admin_aenq_enable(ena_dev);

  return 0;

err_ctrl_intr:
  ena_release_ctrl_intr(adapter);
err_rss_destroy:
  ena_com_rss_destroy(ena_dev);
err_device_destroy:
  ena_com_delete_host_info(ena_dev);
  ena_com_admin_destroy(ena_dev);
  ena_com_mmio_reg_read_request_destroy(ena_dev);
  return rc;
}

struct ena_adapter *ena_probe(pci::device *pci_dev) {
  auto slot = std::ranges::find(ena_adapters, nullptr);
  int rc;

  if (slot == ena_adapters.end()) {
    ena_e("Too many ENA devices");
    return nullptr;
  }

  auto *adapter = aligned_new<ena_adapter>();
  adapter->pci_dev = pci_dev;

  /* Bus mastering lets the device DMA and raise MSI-X; a kexec'ing Linux
   * leaves it off.
   */
  pci_dev->set_bus_master(true);

  rc = ena_dev_init(adapter);
  if (rc) {
    ena_e("Cannot initialize device, rc: %d", rc);
    ena_unmap_bars(pci_dev);
    delete adapter;
    return nullptr;
  }

  *slot = adapter;
  return adapter;
}

/* The IO queues have to be destroyed by whoever created them before this. */
void ena_remove(struct ena_adapter *adapter) {
  struct ena_com_dev *ena_dev = &adapter->ena_dev;

  ena_com_set_admin_running_state(ena_dev, false);
  ena_com_abort_admin_commands(ena_dev);
  ena_com_wait_for_abort_completion(ena_dev);
  ena_release_ctrl_intr(adapter);

  ena_com_rss_destroy(ena_dev);
  ena_com_delete_host_info(ena_dev);
  ena_com_admin_destroy(ena_dev);
  ena_com_mmio_reg_read_request_destroy(ena_dev);

  ena_unmap_bars(adapter->pci_dev);
  *std::ranges::find(ena_adapters, adapter) = nullptr;
  delete adapter;
}

} // namespace

void ena_rss_key_fill(void *key, size_t size) {
  assert(size <= ena_rss_key.size());
  memcpy(key, ena_rss_key.data(), size);
}

/*********************************************************************
 *  The kernel's driver interface
 *********************************************************************/
namespace ena {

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
  ena_i("%02x:%02x.%x mac %02x:%02x:%02x:%02x:%02x:%02x, %u queue pairs, max "
        "MTU %u",
        bus, device, func, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
        _adapter->max_num_io_queues, _adapter->max_mtu);
}

/*********************************************************************
 *  One-time bring-up of the work request path (ena_wr.hh)
 *********************************************************************/
ena_adapter *device(unsigned index) {
  return index < ena_adapters.size() ? ena_adapters[index] : nullptr;
}

/* The probe has set up the queue, the handlers and the interrupt. */
int aenq_init(ena_adapter *adapter) {
  int rc;

  rc = ena_com_set_aenq_config(&adapter->ena_dev, adapter->all_aenq_groups);
  if (rc != 0)
    ena_e("Cannot configure AENQ groups, rc=%d", rc);

  return rc;
}

static int create_queue(ena_com_dev *dev, struct ena_com_create_io_ctx *ctx,
                        u32 max_depth, cq &c) {
  const struct ena_com_io_cq *io_cq;
  int rc;

  /* The ring indices are masked with depth - 1. */
  if (!std::has_single_bit(ctx->queue_size) || ctx->queue_size > max_depth)
    return ENA_COM_INVAL;

  rc = ena_com_create_io_queue(dev, ctx);
  if (rc) {
    ena_e("Failed to create IO queue (qid:%d), rc: %d", ctx->qid, rc);
    return rc;
  }

  io_cq = &dev->io_cq_queues[ctx->qid];
  c = cq{
      .ring = io_cq->cdesc_addr.virt_addr,
      .entry_size = io_cq->cdesc_entry_size_in_bytes,
      .head = {.depth = ctx->queue_size},
  };
  return 0;
}

static int create_tx_queue(ena_adapter *adapter, u16 index, u16 depth,
                           u32 msix_entry, tx_queue &q, cq &c) {
  ena_com_dev *dev = &adapter->ena_dev;
  struct ena_com_create_io_ctx ctx = {};
  const u16 max_burst = dev->llq_info.max_entries_in_tx_burst;
  const struct ena_com_io_sq *io_sq;
  int rc;

  /* post_send() writes this LLQ layout and no other. */
  if (dev->tx_mem_queue_type != ENA_ADMIN_PLACEMENT_POLICY_DEV ||
      dev->llq_info.desc_list_entry_size != llq_entry_size ||
      dev->llq_info.descs_num_before_header != llq_descs_before_header ||
      dev->llq_info.desc_stride_ctrl != ENA_ADMIN_MULTIPLE_DESCS_PER_ENTRY)
    return ENA_COM_UNSUPPORTED;

  /* A send of kMaxSGLLen segments: its tx descs and the meta desc must be
   * within the device's limit, its LLQ entries within one burst.
   */
  if (adapter->max_tx_sgl_size <= send_wr::kMaxSGLLen ||
      (max_burst && max_burst < llq_entries(send_wr::kMaxSGLLen))) {
    ena_e("Tx limits too small: %u descs per packet, %u entries per burst",
          adapter->max_tx_sgl_size, max_burst);
    return ENA_COM_UNSUPPORTED;
  }

  ctx.mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_DEV;
  ctx.direction = ENA_COM_IO_QUEUE_DIRECTION_TX;
  ctx.queue_size = depth;
  ctx.qid = ENA_IO_TXQ_IDX(index);
  ctx.msix_vector = msix_entry;

  rc = create_queue(dev, &ctx, adapter->max_tx_ring_size, c);
  if (rc)
    return rc;

  io_sq = &dev->io_sq_queues[ctx.qid];
  q = tx_queue{{.db = io_sq->db_addr, .tail = {.depth = depth}},
               io_sq->desc_addr.pbuf_dev_addr,
               max_burst};
  return 0;
}

static int create_rx_queue(ena_adapter *adapter, u16 index, u16 depth,
                           u32 msix_entry, rx_queue &q, cq &c) {
  ena_com_dev *dev = &adapter->ena_dev;
  struct ena_com_create_io_ctx ctx = {};
  const struct ena_com_io_sq *io_sq;
  int rc;

  ctx.mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
  ctx.direction = ENA_COM_IO_QUEUE_DIRECTION_RX;
  ctx.queue_size = depth;
  ctx.qid = ENA_IO_RXQ_IDX(index);
  ctx.msix_vector = msix_entry;

  rc = create_queue(dev, &ctx, adapter->max_rx_ring_size, c);
  if (rc)
    return rc;

  io_sq = &dev->io_sq_queues[ctx.qid];
  q = rx_queue{
      {.db = io_sq->db_addr, .tail = {.depth = depth}},
      reinterpret_cast<ena_eth_io_rx_desc *>(io_sq->desc_addr.virt_addr)};
  return 0;
}

/* Binds the pair's MSI-X entry to a vector that runs `irq`. The entry stays
 * masked.
 */
static int request_io_irq(ena_adapter *adapter, u16 index, sched::cpu *cpu,
                          const qp_irq &irq, msix_vector *&vector) {
  const unsigned entry = ENA_IO_IRQ_IDX(index);

  if (entry >= adapter->pci_dev->msix_get_num_entries()) {
    ena_e("No MSI-X entry for queue pair %u", index);
    return ENA_COM_NO_SPACE;
  }
  if (cpu && cpu->arch.apic_id > max_msix_apic_id) {
    ena_e("MSI-X cannot reach CPU %u, APIC ID %u", cpu->id, cpu->arch.apic_id);
    return ENA_COM_UNSUPPORTED;
  }

  const auto vectors = adapter->intr->request_vectors(1);
  if (vectors.empty())
    return ENA_COM_NO_SPACE;

  adapter->intr->assign_isr(vectors.front(), irq);
  if (!adapter->intr->setup_entry(entry, vectors.front())) {
    adapter->intr->free_vectors(vectors);
    return -EIO;
  }
  /* The entry may only be written while it is masked. */
  if (cpu)
    vectors.front()->set_affinity(cpu);

  vector = vectors.front();
  return 0;
}

int create_qp(ena_adapter *adapter, u16 index, const qp_attr &attr, qp &q) {
  ena_com_dev *dev = &adapter->ena_dev;
  u32 msix_entry = msix_entry_none;
  int rc;

  if (index >= adapter->max_num_io_queues)
    return ENA_COM_INVAL;

  /* As in Linux' ena_unmask_interrupt(), the Tx CQ reaches the vector. */
  qp_irq irq{attr.irq, attr.irq_ctx, &dev->io_cq_queues[ENA_IO_TXQ_IDX(index)]};

  q.irq = nullptr;
  if (attr.irq) {
    rc = request_io_irq(adapter, index, attr.irq_cpu, irq, q.irq);
    if (rc)
      return rc;
    msix_entry = ENA_IO_IRQ_IDX(index);
  }

  rc =
      create_tx_queue(adapter, index, attr.tx_depth, msix_entry, q.tx, q.tx_cq);
  if (rc)
    goto err_free_irq;

  rc =
      create_rx_queue(adapter, index, attr.rx_depth, msix_entry, q.rx, q.rx_cq);
  if (rc)
    goto err_destroy_tx;

  /* The pair is complete, so the handler may run from here on. */
  if (q.irq) {
    irq.unmask();
    q.irq->msix_unmask_entries();
  }
  return 0;

err_destroy_tx:
  ena_com_destroy_io_queue(dev, ENA_IO_TXQ_IDX(index));
err_free_irq:
  if (q.irq) {
    adapter->intr->free_vectors({q.irq});
    q.irq = nullptr;
  }
  return rc;
}

void destroy_qp(ena_adapter *adapter, u16 index, qp &q) {
  ena_com_dev *dev = &adapter->ena_dev;

  /* The handler uses the queues and unmasks, so it is stopped first.
   * Interrupts are handled inside an RCU read section.
   */
  if (q.irq) {
    q.irq->msix_mask_entries();
    osv::rcu_synchronize();
  }

  ena_com_destroy_io_queue(dev, ENA_IO_TXQ_IDX(index));
  ena_com_destroy_io_queue(dev, ENA_IO_RXQ_IDX(index));

  if (q.irq) {
    adapter->intr->free_vectors({q.irq});
    q.irq = nullptr;
  }
}

int rss_init(ena_adapter *adapter, u16 nr_rx_queues) {
  ena_com_dev *dev = &adapter->ena_dev;
  int rc;

  if (!nr_rx_queues)
    return ENA_COM_INVAL;

  for (unsigned int i = 0; i < 1u << dev->rss.tbl_log_size; i++) {
    rc = ena_com_indirect_table_fill_entry(dev, i,
                                           ENA_IO_RXQ_IDX(i % nr_rx_queues));
    if (unlikely(rc != 0)) {
      ena_e("Failed to fill indirection table entry %u", i);
      return rc;
    }
  }

  rc = ena_com_indirect_table_set(dev);
  if (unlikely(rc != 0))
    ena_e("Failed to set indirection table in the device");

  return rc;
}

int get_basic_stats(ena_adapter *adapter, basic_stats &stats) {
  constexpr auto merge = [](u32 high, u32 low) {
    return (u64(high) << 32) | low;
  };
  ena_admin_basic_stats raw{};
  int rc;

  rc = ena_com_get_dev_basic_stats(&adapter->ena_dev, &raw);
  if (rc)
    return rc;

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
