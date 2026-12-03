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

/* More queue pairs than this are not used, whatever the device offers. */
constexpr u32 max_io_queue_pairs = 128;

/* What a queue without an interrupt gets as its MSI-X entry, as in the DPDK
 * driver.
 */
constexpr u32 msix_entry_none = std::numeric_limits<u32>::max();

/* apic_driver::compose_msix() takes the destination as u8. */
constexpr u32 max_msix_apic_id = std::numeric_limits<u8>::max();

/* The layout of ENA_ADMIN_MAX_QUEUES_EXT this driver reads. */
constexpr u8 max_queue_ext_version = 1;

/* The device reads the host info as one page. */
constexpr size_t host_info_size = 4096;

constinit std::array<ena_adapter *, 32> ena_adapters{};

/* What the probe reads from the device. */
struct ena_dev_features {
  struct ena_admin_queue_feature_desc max_queues;
  struct ena_admin_queue_ext_feature_desc max_queue_ext;
  struct ena_admin_device_attr_feature_desc dev_attr;
  struct ena_admin_feature_aenq_desc aenq;
  struct ena_admin_feature_offload_desc offload;
  struct ena_admin_feature_llq_desc llq;
};

/* Runs an admin command and waits for its completion. */
template <class Cmd, class Resp>
int admin_exec(struct ena_com_dev *ena_dev, Cmd &cmd, Resp &resp) {
  return ena_com_execute_admin_command(
      &ena_dev->admin_queue, reinterpret_cast<ena_admin_aq_entry *>(&cmd),
      sizeof(cmd), reinterpret_cast<ena_admin_acq_entry *>(&resp),
      sizeof(resp));
}

/* Runs a GET_FEATURE or SET_FEATURE command. With `len` the device reads or
 * writes the feature's data at `addr` while it executes the command. The
 * device attributes are what tells which other features there are.
 */
template <class Cmd, class Resp>
int feature_exec(struct ena_com_dev *ena_dev, enum ena_admin_aq_opcode opcode,
                 enum ena_admin_aq_feature_id feature_id, Cmd &cmd, Resp &resp,
                 dma_addr_t addr = 0, u32 len = 0) {
  if (feature_id != ENA_ADMIN_DEVICE_ATTRIBUTES &&
      !(ena_dev->supported_features & BIT(feature_id)))
    return ENA_COM_UNSUPPORTED;

  cmd.aq_common_descriptor.opcode = opcode;
  cmd.feat_common.feature_id = feature_id;
  if (len) {
    cmd.aq_common_descriptor.flags =
        ENA_ADMIN_AQ_COMMON_DESC_CTRL_DATA_INDIRECT_MASK;
    cmd.control_buffer.length = len;

    int rc = ena_com_mem_addr_set(ena_dev, &cmd.control_buffer.address, addr);
    if (rc)
      return rc;
  }

  return admin_exec(ena_dev, cmd, resp);
}

/* Reads a feature in the given version of its layout. */
int get_feature(struct ena_com_dev *ena_dev,
                enum ena_admin_aq_feature_id feature_id,
                struct ena_admin_get_feat_resp &resp, u8 version = 0) {
  struct ena_admin_get_feat_cmd cmd = {};

  cmd.feat_common.feature_version = version;
  return feature_exec(ena_dev, ENA_ADMIN_GET_FEATURE, feature_id, cmd, resp);
}

/* Zeroed memory for the data of one admin command. `virt` is NULL if the
 * allocation failed.
 */
template <class T> struct ctrl_buf {
  explicit ctrl_buf(size_t count = 1)
      : bytes(count * sizeof(T)),
        virt(static_cast<T *>(
            ena_shim_alloc_coherent(bytes, ENA_CACHE_LINE_SIZE, &phys))) {}
  ~ctrl_buf() { ena_shim_free_coherent(virt); }

  ctrl_buf(const ctrl_buf &) = delete;
  ctrl_buf &operator=(const ctrl_buf &) = delete;

  u32 bytes;
  dma_addr_t phys;
  T *virt;
};

/* Microsoft RSS verification key. The ENA HW interprets the key in reverse
 * byte order.
 */
constexpr auto ena_rss_key = [] {
  std::array<u8, sizeof(ena_admin_feature_rss_flow_hash_control::key)> key = {
      0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67,
      0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0, 0xd0, 0xca, 0x2b, 0xcb,
      0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3, 0x80, 0x30,
      0xf2, 0x0c, 0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
  };

  std::ranges::reverse(key);
  return key;
}();

/* What the RSS hash is computed over: addresses and ports for TCP and UDP,
 * addresses for other IP traffic.
 */
struct rss_hash_input {
  enum ena_admin_flow_hash_proto proto;
  u16 fields;
};

constexpr auto rss_hash_inputs = [] {
  constexpr u16 l2 = ENA_ADMIN_RSS_L2_DA | ENA_ADMIN_RSS_L2_SA;
  constexpr u16 l3 = ENA_ADMIN_RSS_L3_SA | ENA_ADMIN_RSS_L3_DA;
  constexpr u16 l4 = l3 | ENA_ADMIN_RSS_L4_DP | ENA_ADMIN_RSS_L4_SP;

  return std::to_array<rss_hash_input>({
      {ENA_ADMIN_RSS_TCP4, l4},
      {ENA_ADMIN_RSS_UDP4, l4},
      {ENA_ADMIN_RSS_TCP6, l4},
      {ENA_ADMIN_RSS_UDP6, l4},
      {ENA_ADMIN_RSS_IP4, l3},
      {ENA_ADMIN_RSS_IP6, l3},
      {ENA_ADMIN_RSS_IP4_FRAG, l3},
      {ENA_ADMIN_RSS_NOT_IP, l2},
  });
}();

/* The entries of the indirection table are 16-bit queue ids. */
constexpr u16 max_rss_table_log_size = 16;

/* ena_admin_feature_rss_ind_table::inline_index when the whole table is set. */
constexpr u32 rss_no_inline_entry = std::numeric_limits<u32>::max();

/* Called by ena::poll_aenq() for every event the device has posted. */
void ena_handle_aenq_event(struct ena_adapter *adapter,
                           const struct ena_admin_aenq_entry &event) {
  switch (event.aenq_common_desc.group) {
  case ENA_ADMIN_LINK_CHANGE: {
    auto *desc =
        reinterpret_cast<const ena_admin_aenq_link_change_desc *>(&event);

    adapter->link_status =
        desc->flags & ENA_ADMIN_AENQ_LINK_CHANGE_DESC_LINK_STATUS_MASK;
    break;
  }
  case ENA_ADMIN_CONF_NOTIFICATIONS: {
    auto *desc =
        reinterpret_cast<const ena_admin_aenq_conf_notifications_desc *>(
            &event);

    for (u64 bitmap = desc->notifications_bitmap; bitmap; bitmap &= bitmap - 1)
      ena_w("Sub-optimal configuration notification code: %d",
            std::countr_zero(bitmap) + 1);
    break;
  }
  default:
    ena_e("Unknown event was received or event with unimplemented handler");
  }
}

void ena_config_host_info(struct ena_adapter *adapter) {
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  adapter->host_info = ena::dma_buf(host_info_size);
  if (!adapter->host_info) {
    ena_e("Cannot allocate host info");
    return;
  }

  auto *host_info = adapter->host_info.as<ena_admin_host_info>();

  host_info->ena_spec_version =
      (ENA_COMMON_SPEC_VERSION_MAJOR << ENA_REGS_VERSION_MAJOR_VERSION_SHIFT) |
      ENA_COMMON_SPEC_VERSION_MINOR;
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

  /* This runs before the device's features are read, so the command is not
   * checked against them.
   */
  cmd.aq_common_descriptor.opcode = ENA_ADMIN_SET_FEATURE;
  cmd.feat_common.feature_id = ENA_ADMIN_HOST_ATTR_CONFIG;

  rc = ena_com_mem_addr_set(ena_dev, &cmd.u.host_attr.os_info_ba,
                            adapter->host_info.phys());
  if (!rc)
    rc = admin_exec(ena_dev, cmd, resp);
  if (rc) {
    if (rc == ENA_COM_UNSUPPORTED)
      ena_w("Cannot set host attributes");
    else
      ena_e("Cannot set host attributes");

    adapter->host_info.reset();
  }
}

/* Reads the device's attributes, which also tell the features it supports,
 * and the features the probe needs.
 */
int ena_get_dev_features(struct ena_com_dev *ena_dev,
                         struct ena_dev_features *feat) {
  struct ena_admin_get_feat_resp resp;
  int rc;

  rc = get_feature(ena_dev, ENA_ADMIN_DEVICE_ATTRIBUTES, resp);
  if (rc)
    return rc;

  feat->dev_attr = resp.u.dev_attr;
  ena_dev->supported_features = resp.u.dev_attr.supported_features;
  ena_dev->capabilities = resp.u.dev_attr.capabilities;

  if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
    rc = get_feature(ena_dev, ENA_ADMIN_MAX_QUEUES_EXT, resp,
                     max_queue_ext_version);
    if (rc)
      return rc;

    if (resp.u.max_queue_ext.version != max_queue_ext_version)
      return ENA_COM_INVAL;

    feat->max_queue_ext = resp.u.max_queue_ext;
  } else {
    rc = get_feature(ena_dev, ENA_ADMIN_MAX_QUEUES_NUM, resp);
    if (rc)
      return rc;

    feat->max_queues = resp.u.max_queue;
  }

  rc = get_feature(ena_dev, ENA_ADMIN_AENQ_CONFIG, resp);
  if (rc)
    return rc;

  feat->aenq = resp.u.aenq;

  rc = get_feature(ena_dev, ENA_ADMIN_STATELESS_OFFLOAD_CONFIG, resp);
  if (rc)
    return rc;

  feat->offload = resp.u.offload;

  rc = get_feature(ena_dev, ENA_ADMIN_LLQ, resp,
                   ENA_ADMIN_LLQ_FEATURE_VERSION_1);
  if (!rc)
    feat->llq = resp.u.llq;
  else if (rc == ENA_COM_UNSUPPORTED)
    feat->llq = {};
  else
    return rc;

  return 0;
}

int ena_calc_io_queue_size(struct ena_adapter *adapter,
                           struct ena_dev_features *get_feat_ctx) {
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

    if (adapter->llq) {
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

    if (adapter->llq) {
      max_tx_queue_size = std::min<u32>(max_tx_queue_size, dev->max_llq_depth);
    } else {
      max_tx_queue_size =
          std::min<u32>(max_tx_queue_size, max_queues->max_sq_depth);
    }
  }

  /* Round down to the nearest power of 2 */
  max_rx_queue_size = std::bit_floor(max_rx_queue_size);
  max_tx_queue_size = std::bit_floor(max_tx_queue_size);

  if (adapter->llq) {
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
                    struct ena_dev_features *get_feat_ctx) {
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
  rc = ena_com_admin_init(ena_dev);
  if (rc) {
    ena_e("Cannot initialize ENA admin queue");
    goto err_mmio_read_less;
  }

  rc = adapter->aenq.init(*ena_dev);
  if (rc) {
    ena_e("Cannot initialize ENA event queue");
    goto err_admin_init;
  }

  /* The admin queue is always polled. This also masks the admin interrupt,
   * which the events share, so they are polled as well (ena::poll_aenq()).
   */
  ena_com_set_admin_polling_mode(ena_dev, true);

  ena_config_host_info(adapter);

  /* Get Device Attributes and features */
  rc = ena_get_dev_features(ena_dev, get_feat_ctx);
  if (rc) {
    ena_e("Cannot get attribute for ENA device, rc: %d", rc);
    goto err_aenq_init;
  }

  aenq_groups = BIT(ENA_ADMIN_LINK_CHANGE) | BIT(ENA_ADMIN_CONF_NOTIFICATIONS);

  aenq_groups &= get_feat_ctx->aenq.supported_groups;

  adapter->all_aenq_groups = aenq_groups;

  return 0;

err_aenq_init:
  adapter->host_info.reset();
  adapter->aenq.destroy();

err_admin_init:
  ena_com_admin_destroy(ena_dev);

err_mmio_read_less:
  ena_com_mmio_reg_read_request_destroy(ena_dev);

  return rc;
}

/* Asks the device for the one LLQ entry layout post_send() writes
 * (ena_wr.hh): [meta desc][tx desc][pushed header] in 256 bytes, further tx
 * descs in entries of their own. There is no fallback, as nothing here could
 * use another layout or a Tx queue in host memory.
 */
int ena_config_llq(struct ena_adapter *adapter, void *dev_mem_base,
                   const struct ena_admin_feature_llq_desc *llq) {
  static_assert(ena::llq_entry_size == 256);
  static_assert(ena::llq_descs_before_header == 2);
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  if (!(ena_dev->supported_features & BIT(ENA_ADMIN_LLQ)) ||
      !llq->max_llq_num) {
    ena_w("LLQ is not supported");
    return ENA_COM_UNSUPPORTED;
  }

  if (dev_mem_base == nullptr) {
    ena_e("LLQ is advertised as supported, but device doesn't expose mem bar");
    return ENA_COM_UNSUPPORTED;
  }

  if (!(llq->header_location_ctrl_supported & ENA_ADMIN_INLINE_HEADER) ||
      !(llq->descriptors_stride_ctrl_supported &
        ENA_ADMIN_MULTIPLE_DESCS_PER_ENTRY) ||
      !(llq->entry_size_ctrl_supported & ENA_ADMIN_LIST_ENTRY_SIZE_256B) ||
      !(llq->desc_num_before_header_supported &
        ENA_ADMIN_LLQ_NUM_DESCS_BEFORE_HEADER_2)) {
    ena_w("Device lacks the LLQ layout, supported: header location 0x%x, "
          "stride 0x%x, entry size 0x%x, descs before header 0x%x",
          llq->header_location_ctrl_supported,
          llq->descriptors_stride_ctrl_supported,
          llq->entry_size_ctrl_supported,
          llq->desc_num_before_header_supported);
    return ENA_COM_UNSUPPORTED;
  }

  /* The driver provides only the enabled feature values to the device,
   * which in turn, checks if they are supported.
   */
  cmd.aq_common_descriptor.opcode = ENA_ADMIN_SET_FEATURE;
  cmd.feat_common.feature_id = ENA_ADMIN_LLQ;

  cmd.u.llq.header_location_ctrl_enabled = ENA_ADMIN_INLINE_HEADER;
  cmd.u.llq.entry_size_ctrl_enabled = ENA_ADMIN_LIST_ENTRY_SIZE_256B;
  cmd.u.llq.desc_num_before_header_enabled =
      ENA_ADMIN_LLQ_NUM_DESCS_BEFORE_HEADER_2;
  cmd.u.llq.descriptors_stride_ctrl_enabled =
      ENA_ADMIN_MULTIPLE_DESCS_PER_ENTRY;

  cmd.u.llq.accel_mode.u.set.enabled_flags =
      BIT(ENA_ADMIN_DISABLE_META_CACHING) | BIT(ENA_ADMIN_LIMIT_TX_BURST);

  rc = admin_exec(ena_dev, cmd, resp);
  if (unlikely(rc)) {
    ena_e("Failed to set LLQ configurations: %d", rc);
    return rc;
  }

  if (llq->accel_mode.u.get.supported_flags & BIT(ENA_ADMIN_LIMIT_TX_BURST))
    adapter->max_tx_burst =
        llq->accel_mode.u.get.max_tx_burst_size / ena::llq_entry_size;
  adapter->llq = static_cast<u8 *>(dev_mem_base);

  return 0;
}

u32 ena_calc_max_io_queue_num(struct ena_adapter *adapter,
                              struct ena_dev_features *get_feat_ctx) {
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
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
  if (adapter->llq)
    io_tx_sq_num = get_feat_ctx->llq.max_llq_num;

  max_num_io_queues = std::min<u32>(max_io_queue_pairs, io_rx_num);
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

/* The receive buffers must hold any packet, so the largest one is fixed here
 * once.
 */
void ena_set_max_mtu(struct ena_adapter *adapter) {
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  cmd.u.mtu.mtu = adapter->max_mtu;
  rc = feature_exec(&adapter->ena_dev, ENA_ADMIN_SET_FEATURE, ENA_ADMIN_MTU,
                    cmd, resp);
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

/* MSI-X entry 0 would signal the admin and AENQ queues. The device keeps it
 * masked, so nothing is bound to it: MSI-X is enabled for the queue pairs
 * only.
 */
int ena_enable_msix(struct ena_adapter *adapter) {
  pci::device *pci_dev = adapter->pci_dev;

  if (!pci_dev->is_msix())
    return -ENOTSUP;

  adapter->intr = std::make_unique<interrupt_manager>(pci_dev);
  pci_dev->msix_enable();

  return 0;
}

int ena_dev_init(struct ena_adapter *adapter) {
  pci::device *pci_dev = adapter->pci_dev;
  struct ena_com_dev *ena_dev = &adapter->ena_dev;
  struct ena_dev_features get_feat_ctx;
  void *regs, *dev_mem_base;
  int rc;

  regs = ena_map_bar(pci_dev, ena_bar::regs, false);
  if (!regs) {
    ena_e("Failed to access the registers BAR");
    return -ENXIO;
  }
  ena_dev->reg_bar = static_cast<u8 *>(regs);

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

  if (ena_config_llq(adapter, dev_mem_base, &get_feat_ctx.llq))
    ena_w("No LLQ with %u byte entries, no queue pairs can be created",
          ena::llq_entry_size);
  else
    ena_i("LLQ with %u byte entries, Tx burst limit %u", ena::llq_entry_size,
          adapter->max_tx_burst);

  adapter->max_num_io_queues =
      ena_calc_max_io_queue_num(adapter, &get_feat_ctx);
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

  rc = ena_enable_msix(adapter);
  if (unlikely(rc < 0)) {
    ena_e("Failed to enable MSI-X");
    goto err_device_destroy;
  }
  adapter->aenq.enable();

  return 0;

err_device_destroy:
  adapter->host_info.reset();
  adapter->aenq.destroy();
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
  adapter->intr.reset();

  adapter->host_info.reset();
  adapter->aenq.destroy();
  ena_com_admin_destroy(ena_dev);
  ena_com_mmio_reg_read_request_destroy(ena_dev);

  ena_unmap_bars(adapter->pci_dev);
  *std::ranges::find(ena_adapters, adapter) = nullptr;
  delete adapter;
}

} // namespace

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

/* The probe has set up the queue. */
int aenq_init(ena_adapter *adapter) {
  ena_com_dev *dev = &adapter->ena_dev;
  const u32 groups = adapter->all_aenq_groups;
  struct ena_admin_get_feat_resp get_resp;
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  rc = get_feature(dev, ENA_ADMIN_AENQ_CONFIG, get_resp);
  if (!rc && (get_resp.u.aenq.supported_groups & groups) != groups) {
    ena_w("AENQ groups 0x%x are not supported (0x%x)", groups,
          get_resp.u.aenq.supported_groups);
    rc = ENA_COM_UNSUPPORTED;
  }
  if (!rc) {
    cmd.u.aenq.enabled_groups = groups;
    rc = feature_exec(dev, ENA_ADMIN_SET_FEATURE, ENA_ADMIN_AENQ_CONFIG, cmd,
                      resp);
  }
  if (rc != 0)
    ena_e("Cannot configure AENQ groups, rc=%d", rc);

  return rc;
}

void poll_aenq(ena_adapter *adapter) {
  adapter->aenq.poll([adapter](const ena_admin_aenq_entry &event) {
    ena_handle_aenq_event(adapter, event);
  });
}

/* The ring indices are masked with depth - 1. */
static bool valid_depth(u16 depth, u32 max_depth) {
  return std::has_single_bit(depth) && depth <= max_depth;
}

/* A register the device names by its offset in the registers BAR. */
static volatile u32 *io_reg(const ena_com_dev *dev, u32 offset) {
  return reinterpret_cast<volatile u32 *>(dev->reg_bar + offset);
}

/* Allocates the ring and creates the queue. Only the pair's interrupt needs
 * the unmask register.
 */
template <completion_desc Cdesc>
static int create_cq(ena_com_dev *dev, u16 depth, u32 msix_entry, cq<Cdesc> &c,
                     volatile u32 **unmask_reg = nullptr) {
  struct ena_admin_aq_create_cq_cmd cmd = {};
  struct ena_admin_acq_create_cq_resp_desc resp;
  dma_addr_t ring_addr;
  void *ring;
  int rc;

  ring = ena_shim_alloc_coherent(depth * sizeof(Cdesc),
                                 ENA_CDESC_RING_SIZE_ALIGNMENT, &ring_addr);
  if (!ring) {
    ena_e("Cannot allocate a completion ring of %u entries", depth);
    return ENA_COM_NO_MEM;
  }

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_CREATE_CQ;
  cmd.cq_caps_1 = ENA_ADMIN_AQ_CREATE_CQ_CMD_INTERRUPT_MODE_ENABLED_MASK;
  cmd.cq_caps_2 = (sizeof(Cdesc) / sizeof(u32)) &
                  ENA_ADMIN_AQ_CREATE_CQ_CMD_CQ_ENTRY_SIZE_WORDS_MASK;
  cmd.cq_depth = depth;
  cmd.msix_vector = msix_entry;

  rc = ena_com_mem_addr_set(dev, &cmd.cq_ba, ring_addr);
  if (!rc)
    rc = admin_exec(dev, cmd, resp);
  if (rc) {
    ena_e("Failed to create IO CQ, rc: %d", rc);
    ena_shim_free_coherent(ring);
    return rc;
  }

  c = {.ring = static_cast<const Cdesc *>(ring),
       .head = {.depth = depth},
       .idx = resp.cq_idx};
  if (unmask_reg)
    *unmask_reg = io_reg(dev, resp.cq_interrupt_unmask_register_offset);
  return 0;
}

template <completion_desc Cdesc>
static void destroy_cq(ena_com_dev *dev, cq<Cdesc> &c) {
  struct ena_admin_aq_destroy_cq_cmd cmd = {};
  struct ena_admin_acq_destroy_cq_resp_desc resp;
  int rc;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_DESTROY_CQ;
  cmd.cq_idx = c.idx;

  rc = admin_exec(dev, cmd, resp);
  if (rc && rc != ENA_COM_NO_DEVICE)
    ena_e("Failed to destroy IO CQ, rc: %d", rc);

  ena_shim_free_coherent(const_cast<Cdesc *>(c.ring));
  c.ring = nullptr;
}

/* Creates a submission queue that completes into CQ `cq_idx`. With host
 * placement its ring is at `ring_addr`, with device placement it is an LLQ.
 */
static int create_sq(ena_com_dev *dev, ena_admin_sq_direction direction,
                     ena_admin_placement_policy_type placement,
                     dma_addr_t ring_addr, u16 depth, u16 cq_idx,
                     ena_admin_acq_create_sq_resp_desc &resp) {
  struct ena_admin_aq_create_sq_cmd cmd = {};
  int rc = 0;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_CREATE_SQ;
  cmd.sq_identity =
      ENA_FIELD_PREP(direction, ENA_ADMIN_AQ_CREATE_SQ_CMD_SQ_DIRECTION_MASK,
                     ENA_ADMIN_AQ_CREATE_SQ_CMD_SQ_DIRECTION_SHIFT);
  cmd.sq_caps_2 =
      (placement & ENA_ADMIN_AQ_CREATE_SQ_CMD_PLACEMENT_POLICY_MASK) |
      ENA_FIELD_PREP(ENA_ADMIN_COMPLETION_POLICY_DESC,
                     ENA_ADMIN_AQ_CREATE_SQ_CMD_COMPLETION_POLICY_MASK,
                     ENA_ADMIN_AQ_CREATE_SQ_CMD_COMPLETION_POLICY_SHIFT);
  cmd.sq_caps_3 = ENA_ADMIN_AQ_CREATE_SQ_CMD_IS_PHYSICALLY_CONTIGUOUS_MASK;
  cmd.cq_idx = cq_idx;
  cmd.sq_depth = depth;

  if (placement == ENA_ADMIN_PLACEMENT_POLICY_HOST)
    rc = ena_com_mem_addr_set(dev, &cmd.sq_ba, ring_addr);
  if (!rc)
    rc = admin_exec(dev, cmd, resp);
  if (rc)
    ena_e("Failed to create IO SQ, rc: %d", rc);
  return rc;
}

static void destroy_sq(ena_com_dev *dev, ena_admin_sq_direction direction,
                       const sq &q) {
  struct ena_admin_aq_destroy_sq_cmd cmd = {};
  struct ena_admin_acq_destroy_sq_resp_desc resp;
  int rc;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_DESTROY_SQ;
  cmd.sq.sq_identity = ENA_FIELD_PREP(direction, ENA_ADMIN_SQ_SQ_DIRECTION_MASK,
                                      ENA_ADMIN_SQ_SQ_DIRECTION_SHIFT);
  cmd.sq.sq_idx = q.idx;

  rc = admin_exec(dev, cmd, resp);
  if (rc && rc != ENA_COM_NO_DEVICE)
    ena_e("Failed to destroy IO SQ, rc: %d", rc);
}

static int create_tx_queue(ena_adapter *adapter, u16 depth, u32 msix_entry,
                           tx_queue &q, send_cq &c, volatile u32 **unmask_reg) {
  ena_com_dev *dev = &adapter->ena_dev;
  struct ena_admin_acq_create_sq_resp_desc resp;
  const u16 max_burst = adapter->max_tx_burst;
  int rc;

  /* post_send() writes the LLQ layout the probe asks for and no other. */
  if (!adapter->llq)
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

  if (!valid_depth(depth, adapter->max_tx_ring_size))
    return ENA_COM_INVAL;

  rc = create_cq(dev, depth, msix_entry, c, unmask_reg);
  if (rc)
    return rc;

  /* The ring is the device's: the LLQ in the memory BAR. */
  rc = create_sq(dev, ENA_ADMIN_SQ_DIRECTION_TX, ENA_ADMIN_PLACEMENT_POLICY_DEV,
                 0, depth, c.idx, resp);
  if (rc) {
    destroy_cq(dev, c);
    return rc;
  }

  q = tx_queue{{.db = io_reg(dev, resp.sq_doorbell_offset),
                .tail = {.depth = depth},
                .idx = resp.sq_idx},
               adapter->llq + resp.llq_descriptors_offset,
               max_burst};
  return 0;
}

static void destroy_tx_queue(ena_com_dev *dev, tx_queue &q, send_cq &c) {
  destroy_sq(dev, ENA_ADMIN_SQ_DIRECTION_TX, q);
  destroy_cq(dev, c);
}

static int create_rx_queue(ena_adapter *adapter, u16 depth, u32 msix_entry,
                           rx_queue &q, recv_cq &c) {
  ena_com_dev *dev = &adapter->ena_dev;
  struct ena_admin_acq_create_sq_resp_desc resp;
  dma_addr_t ring_addr;
  void *ring;
  int rc;

  if (!valid_depth(depth, adapter->max_rx_ring_size))
    return ENA_COM_INVAL;

  ring = ena_shim_alloc_coherent(depth * sizeof(ena_eth_io_rx_desc),
                                 ENA_CACHE_LINE_SIZE, &ring_addr);
  if (!ring) {
    ena_e("Cannot allocate an Rx ring of %u entries", depth);
    return ENA_COM_NO_MEM;
  }

  rc = create_cq(dev, depth, msix_entry, c);
  if (rc)
    goto err_free_ring;

  rc =
      create_sq(dev, ENA_ADMIN_SQ_DIRECTION_RX, ENA_ADMIN_PLACEMENT_POLICY_HOST,
                ring_addr, depth, c.idx, resp);
  if (rc)
    goto err_destroy_cq;

  q = rx_queue{{.db = io_reg(dev, resp.sq_doorbell_offset),
                .tail = {.depth = depth},
                .idx = resp.sq_idx},
               static_cast<ena_eth_io_rx_desc *>(ring)};
  return 0;

err_destroy_cq:
  destroy_cq(dev, c);
err_free_ring:
  ena_shim_free_coherent(ring);
  return rc;
}

static void destroy_rx_queue(ena_com_dev *dev, rx_queue &q, recv_cq &c) {
  destroy_sq(dev, ENA_ADMIN_SQ_DIRECTION_RX, q);
  destroy_cq(dev, c);
  ena_shim_free_coherent(q.ring);
  q.ring = nullptr;
}

/* Binds the pair's MSI-X entry to a vector. The entry stays masked and the
 * vector has no handler yet.
 */
static int request_io_irq(ena_adapter *adapter, u16 index, sched::cpu *cpu,
                          msix_vector *&vector) {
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
  volatile u32 *unmask_reg;
  int rc;

  if (index >= adapter->max_num_io_queues)
    return ENA_COM_INVAL;

  q.irq = nullptr;
  if (attr.irq) {
    rc = request_io_irq(adapter, index, attr.irq_cpu, q.irq);
    if (rc)
      return rc;
    msix_entry = ENA_IO_IRQ_IDX(index);
  }

  /* As in Linux' ena_unmask_interrupt(), the Tx CQ reaches the vector. */
  rc = create_tx_queue(adapter, attr.tx_depth, msix_entry, q.tx, q.tx_cq,
                       &unmask_reg);
  if (rc)
    goto err_free_irq;

  rc = create_rx_queue(adapter, attr.rx_depth, msix_entry, q.rx, q.rx_cq);
  if (rc)
    goto err_destroy_tx;

  /* The pair is complete, so the handler may run from here on. */
  if (q.irq) {
    const qp_irq irq{attr.irq, attr.irq_ctx, unmask_reg};

    adapter->intr->assign_isr(q.irq, irq);
    irq.unmask();
    q.irq->msix_unmask_entries();
  }
  return 0;

err_destroy_tx:
  destroy_tx_queue(dev, q.tx, q.tx_cq);
err_free_irq:
  if (q.irq) {
    adapter->intr->free_vectors({q.irq});
    q.irq = nullptr;
  }
  return rc;
}

void destroy_qp(ena_adapter *adapter, qp &q) {
  ena_com_dev *dev = &adapter->ena_dev;

  /* The handler uses the queues and unmasks, so it is stopped first.
   * Interrupts are handled inside an RCU read section.
   */
  if (q.irq) {
    q.irq->msix_mask_entries();
    osv::rcu_synchronize();
  }

  destroy_tx_queue(dev, q.tx, q.tx_cq);
  destroy_rx_queue(dev, q.rx, q.rx_cq);

  if (q.irq) {
    adapter->intr->free_vectors({q.irq});
    q.irq = nullptr;
  }
}

/* Selects Toeplitz with ena_rss_key and init value 0. */
static int rss_set_hash_function(ena_com_dev *dev) {
  struct ena_admin_get_feat_cmd get_cmd = {};
  struct ena_admin_get_feat_resp get_resp;
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  rc = feature_exec(dev, ENA_ADMIN_GET_FEATURE, ENA_ADMIN_RSS_HASH_FUNCTION,
                    get_cmd, get_resp);
  if (rc)
    return rc;
  if (!(get_resp.u.flow_hash_func.supported_func & BIT(ENA_ADMIN_TOEPLITZ)))
    return ENA_COM_UNSUPPORTED;

  ctrl_buf<ena_admin_feature_rss_flow_hash_control> key;
  if (!key.virt)
    return ENA_COM_NO_MEM;

  /* The device stores the key as an array of 32-bit parts. */
  key.virt->key_parts = std::size(key.virt->key);
  memcpy(key.virt->key, ena_rss_key.data(), ena_rss_key.size());

  cmd.u.flow_hash_func.selected_func = BIT(ENA_ADMIN_TOEPLITZ);

  return feature_exec(dev, ENA_ADMIN_SET_FEATURE, ENA_ADMIN_RSS_HASH_FUNCTION,
                      cmd, resp, key.phys, key.bytes);
}

/* Selects rss_hash_inputs. The protocols it does not name keep the device's
 * selection.
 */
static int rss_set_hash_fields(ena_com_dev *dev) {
  struct ena_admin_get_feat_cmd get_cmd = {};
  struct ena_admin_get_feat_resp get_resp;
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  ctrl_buf<ena_admin_feature_rss_hash_control> ctrl;
  if (!ctrl.virt)
    return ENA_COM_NO_MEM;

  rc = feature_exec(dev, ENA_ADMIN_GET_FEATURE, ENA_ADMIN_RSS_HASH_INPUT,
                    get_cmd, get_resp, ctrl.phys, ctrl.bytes);
  if (rc)
    return rc;

  for (const auto &[proto, fields] : rss_hash_inputs) {
    const u16 supported = ctrl.virt->supported_fields[proto].fields;

    if ((supported & fields) != fields) {
      ena_w("RSS hash fields 0x%x of protocol %d are not supported (0x%x)",
            fields, proto, supported);
      return ENA_COM_UNSUPPORTED;
    }
    ctrl.virt->selected_fields[proto].fields = fields;
  }

  cmd.u.flow_hash_input.enabled_input_sort =
      ENA_ADMIN_FEATURE_RSS_FLOW_HASH_INPUT_L3_SORT_MASK |
      ENA_ADMIN_FEATURE_RSS_FLOW_HASH_INPUT_L4_SORT_MASK;

  return feature_exec(dev, ENA_ADMIN_SET_FEATURE, ENA_ADMIN_RSS_HASH_INPUT,
                      cmd, resp, ctrl.phys, ctrl.bytes);
}

/* Fills the device's indirection table round-robin over the Rx queues. */
static int rss_set_table(ena_com_dev *dev,
                         std::span<const rx_queue *const> rx_queues) {
  struct ena_admin_get_feat_cmd get_cmd = {};
  struct ena_admin_get_feat_resp get_resp;
  struct ena_admin_set_feat_cmd cmd = {};
  struct ena_admin_set_feat_resp resp;
  int rc;

  rc = feature_exec(dev, ENA_ADMIN_GET_FEATURE,
                    ENA_ADMIN_RSS_INDIRECTION_TABLE_CONFIG, get_cmd, get_resp);
  if (rc)
    return rc;

  const u16 log_size = get_resp.u.ind_table.max_size;
  if (log_size > max_rss_table_log_size) {
    ena_e("Indirection table size is too large: log size %u", log_size);
    return ENA_COM_INVAL;
  }

  const size_t entries = size_t{1} << log_size;
  ctrl_buf<ena_admin_rss_ind_table_entry> table(entries);
  if (!table.virt)
    return ENA_COM_NO_MEM;

  for (size_t i = 0; i < entries; i++)
    table.virt[i].cq_idx = rx_queues[i % rx_queues.size()]->idx;

  cmd.u.ind_table.size = log_size;
  cmd.u.ind_table.inline_index = rss_no_inline_entry;

  return feature_exec(dev, ENA_ADMIN_SET_FEATURE,
                      ENA_ADMIN_RSS_INDIRECTION_TABLE_CONFIG, cmd, resp,
                      table.phys, table.bytes);
}

int rss_init(ena_adapter *adapter, std::span<const rx_queue *const> rx_queues) {
  ena_com_dev *dev = &adapter->ena_dev;
  int rc;

  if (rx_queues.empty())
    return ENA_COM_INVAL;

  rc = rss_set_hash_function(dev);
  if (rc == ENA_COM_UNSUPPORTED) {
    ena_w("Setting the RSS hash function is not supported. Using the device "
          "defaults");
  } else if (rc != 0) {
    ena_e("Failed to set RSS hash function in the device, rc: %d", rc);
    return rc;
  }

  rc = rss_set_hash_fields(dev);
  if (rc == ENA_COM_UNSUPPORTED) {
    ena_w(
        "Setting RSS hash fields is not supported. Using the device defaults");
  } else if (rc != 0) {
    ena_e("Failed to set RSS hash fields, rc: %d", rc);
    return rc;
  }

  rc = rss_set_table(dev, rx_queues);
  if (rc != 0)
    ena_e("Failed to set indirection table in the device, rc: %d", rc);

  return rc;
}

int get_basic_stats(ena_adapter *adapter, basic_stats &stats) {
  constexpr auto merge = [](u32 high, u32 low) {
    return (u64(high) << 32) | low;
  };
  struct ena_admin_aq_get_stats_cmd cmd = {};
  struct ena_admin_acq_get_stats_resp resp;
  int rc;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_GET_STATS;
  cmd.type = ENA_ADMIN_GET_STATS_TYPE_BASIC;

  rc = admin_exec(&adapter->ena_dev, cmd, resp);
  if (rc)
    return rc;

  const ena_admin_basic_stats &raw = resp.u.basic_stats;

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
