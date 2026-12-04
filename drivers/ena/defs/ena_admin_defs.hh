/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#pragma once

// The admin queue's commands, their completions and the events of the
// asynchronous event notification queue.

#include <concepts>
#include <type_traits>

#include "ena_common_defs.hh"

namespace ena::admin {

inline constexpr unsigned rss_key_parts = 10;

enum class aq_opcode : u8 {
  create_sq = 1,
  destroy_sq = 2,
  create_cq = 3,
  destroy_cq = 4,
  get_feature = 8,
  set_feature = 9,
  get_stats = 11,
};

enum class aq_completion_status : u8 {
  success = 0,
  resource_allocation_failure = 1,
  bad_opcode = 2,
  unsupported_opcode = 3,
  malformed_request = 4,
  // Additional status is provided in ACQ entry extended_status
  illegal_parameter = 5,
  unknown_error = 6,
  resource_busy = 7,
};

// subcommands for the set/get feature admin commands
enum class aq_feature_id : u8 {
  device_attributes = 1,
  max_queues_num = 2,
  hw_hints = 3,
  llq = 4,
  extra_properties_strings = 5,
  extra_properties_flags = 6,
  max_queues_ext = 7,
  rss_hash_function = 10,
  stateless_offload_config = 11,
  rss_indirection_table_config = 12,
  mtu = 14,
  rss_hash_input = 18,
  interrupt_moderation = 20,
  aenq_config = 26,
  link_config = 27,
  host_attr_config = 28,
  phc_config = 29,
};

// feature version for the set/get aq_feature_id::llq feature admin commands
enum class llq_feature_version : u8 {
  // legacy base version in older drivers
  v0_legacy = 0,
  // support entry_size recommendation by device
  v1 = 1,
};

// device capabilities
enum class aq_caps_id : u32 {
  eni_stats = 0,
  // ENA SRD customer metrics
  ena_srd_info = 1,
  customer_metrics = 2,
  extended_reset_reasons = 3,
  cdesc_mbz = 4,
};

enum class placement_policy_type : u8 {
  // descriptors and headers are in host memory
  host = 1,
  // descriptors and headers are in device memory (a.k.a Low Latency Queue)
  dev = 3,
};

enum class completion_policy_type : u8 {
  // completion queue entry for each sq descriptor
  desc = 0,
  // completion queue entry upon request in sq descriptor
  desc_on_demand = 1,
  // queue head pointer is updated in OS memory upon sq descriptor request
  head_on_demand = 2,
  // queue head pointer is updated in OS memory for each sq descriptor
  head = 3,
};

// basic returns basic_stats, extended a buffer (string format) with
// additional statistics per queue and per device id
enum class get_stats_type : u8 {
  basic = 0,
  extended = 1,
  // extra HW stats for specific network interface
  eni = 2,
  // extra HW stats for ENA SRD
  ena_srd = 3,
  customer_metrics = 4,
};

enum class get_stats_scope : u8 {
  specific_queue = 0,
  eth_traffic = 1,
};

struct aq_common_desc {
  u16 command_id;
  static constexpr field<u16> command_id_bits{11, 0};
  // Reserved: 15:12

  aq_opcode opcode;

  u8 flags;
  static constexpr field<u8> phase{0};
  // control buffer address valid
  static constexpr field<u8> ctrl_data{1};
  // control buffer address points to a page list of control buffers
  static constexpr field<u8> ctrl_data_indirect{2};
  // Reserved: 7:3
};
static_assert(sizeof(aq_common_desc) == 4);

// Points to control data or to a page list chunk, also chains such chunks.
struct ctrl_buff_info {
  u32 length;

  mem_addr address;
};
static_assert(sizeof(ctrl_buff_info) == 12);

struct sq {
  u16 sq_idx;

  u8 sq_identity;
  // 0x1 - Tx; 0x2 - Rx
  static constexpr field<u8> sq_direction{7, 5};
  // Reserved: 4:0

  u8 reserved1;
};
static_assert(sizeof(sq) == 4);

struct aq_entry {
  aq_common_desc aq_common_descriptor;

  union {
    u32 inline_data_w1[3];

    ctrl_buff_info control_buffer;
  } u;

  u32 inline_data_w4[12];
};
static_assert(sizeof(aq_entry) == 64);

struct acq_common_desc {
  // command identifier to associate it with the aq descriptor
  u16 command;
  static constexpr field<u16> command_id{11, 0};
  // Reserved: 15:12

  aq_completion_status status;

  u8 flags;
  static constexpr field<u8> phase{0};
  // Reserved: 7:1

  u16 extended_status;

  // the AQ entry the device has consumed, which can be reused
  u16 sq_head_indx;
};
static_assert(sizeof(acq_common_desc) == 8);

struct acq_entry {
  acq_common_desc acq_common_descriptor;

  u32 response_specific_data[14];
};
static_assert(sizeof(acq_entry) == 64);

struct aq_create_sq_cmd {
  aq_common_desc aq_common_descriptor;

  u8 sq_identity;
  // 0x1 - Tx, 0x2 - Rx
  static constexpr field<u8> sq_direction{7, 5};
  // Reserved: 4:0

  u8 reserved8_w1;

  u8 sq_caps_2;
  // where the descriptors and headers reside, a placement_policy_type
  static constexpr field<u8> placement_policy{3, 0};
  // when the SQ's CQ gets a completion entry, a completion_policy_type
  static constexpr field<u8> completion_policy{6, 4};
  // Reserved: 7

  u8 sq_caps_3;
  // the ring memory is physically contiguous, not split into pages
  static constexpr field<u8> is_physically_contiguous{0};
  // Reserved: 7:1

  // associated completion queue, which must be created before the SQ
  u16 cq_idx;

  // submission queue depth in entries
  u16 sq_depth;

  // SQ physical base address in OS memory, page aligned. Not for an LLQ
  mem_addr sq_ba;

  // queue head writeback location in OS memory, cache aligned. Valid with
  // completion policy head_on_demand or head
  mem_addr sq_head_writeback;

  u32 reserved0_w7;

  u32 reserved0_w8;
};
static_assert(sizeof(aq_create_sq_cmd) == 36);

enum class sq_direction : u8 {
  tx = 1,
  rx = 2,
};

struct acq_create_sq_resp_desc {
  struct acq_common_desc acq_common_desc;

  u16 sq_idx;

  u16 reserved;

  // queue doorbell address as an offset to PCIe MMIO REG BAR
  u32 sq_doorbell_offset;

  // low latency queue ring base address as an offset to PCIe MMIO LLQ_MEM BAR
  u32 llq_descriptors_offset;

  // low latency queue headers' memory as an offset to PCIe MMIO LLQ_MEM BAR
  u32 llq_headers_offset;
};
static_assert(sizeof(acq_create_sq_resp_desc) == 24);

struct aq_destroy_sq_cmd {
  aq_common_desc aq_common_descriptor;

  struct sq sq;
};
static_assert(sizeof(aq_destroy_sq_cmd) == 8);

struct acq_destroy_sq_resp_desc {
  struct acq_common_desc acq_common_desc;
};
static_assert(sizeof(acq_destroy_sq_resp_desc) == 8);

struct aq_create_cq_cmd {
  aq_common_desc aq_common_descriptor;

  u8 cq_caps_1;
  // if set, cq operates in interrupt mode, otherwise - polling
  static constexpr field<u8> interrupt_mode_enabled{5};
  // Reserved: 4:0, 7:6

  u8 cq_caps_2;
  // size of CQ entry in 32-bit words, valid values: 4, 8.
  static constexpr field<u8> cq_entry_size_words{4, 0};
  // Reserved: 7:5

  // completion queue depth in # of entries. must be power of 2
  u16 cq_depth;

  // msix vector assigned to this cq
  u32 msix_vector;

  // cq physical base address in OS memory. CQ must be physically contiguous
  mem_addr cq_ba;
};
static_assert(sizeof(aq_create_cq_cmd) == 20);

struct acq_create_cq_resp_desc {
  struct acq_common_desc acq_common_desc;

  u16 cq_idx;

  // actual cq depth in number of entries
  u16 cq_actual_depth;

  u32 numa_node_register_offset;

  u32 cq_head_db_register_offset;

  u32 cq_interrupt_unmask_register_offset;
};
static_assert(sizeof(acq_create_cq_resp_desc) == 24);

struct aq_destroy_cq_cmd {
  aq_common_desc aq_common_descriptor;

  u16 cq_idx;

  u16 reserved1;
};
static_assert(sizeof(aq_destroy_cq_cmd) == 8);

struct acq_destroy_cq_resp_desc {
  struct acq_common_desc acq_common_desc;
};
static_assert(sizeof(acq_destroy_cq_resp_desc) == 8);

// Extended statistics are placed in the control buffer.
struct aq_get_stats_cmd {
  aq_common_desc aq_common_descriptor;

  union {
    // command specific inline data
    u32 inline_data_w1[3];

    ctrl_buff_info control_buffer;
  } u;

  get_stats_type type;

  get_stats_scope scope;

  u16 reserved3;

  // queue id. used when scope is specific_queue
  u16 queue_idx;

  // 0xFFFF means mine. Only a privileged device gets another device's stats
  u16 device_id;

  // a bitmap representing the requested metric values
  u64 requested_metrics;
};
static_assert(sizeof(aq_get_stats_cmd) == 32);

struct basic_stats {
  u32 tx_bytes_low;

  u32 tx_bytes_high;

  u32 tx_pkts_low;

  u32 tx_pkts_high;

  u32 rx_bytes_low;

  u32 rx_bytes_high;

  u32 rx_pkts_low;

  u32 rx_pkts_high;

  u32 rx_drops_low;

  u32 rx_drops_high;

  u32 tx_drops_low;

  u32 tx_drops_high;

  u32 rx_overruns_low;

  u32 rx_overruns_high;
};
static_assert(sizeof(basic_stats) == 56);

struct acq_get_stats_resp {
  struct acq_common_desc acq_common_desc;

  union {
    u64 raw[7];

    struct basic_stats basic_stats;
  } u;
};
static_assert(sizeof(acq_get_stats_resp) == 64);

struct get_set_feature_common_desc {
  u8 flags;
  // 0x1 - current value; 0x3 - default value
  static constexpr field<u8> select{1, 0};
  // Reserved: 7:3

  aq_feature_id feature_id;

  // Zero based. The driver gives the max version it supports, the device
  // responds with the version it currently supports
  u8 feature_version;

  u8 reserved8;
};
static_assert(sizeof(get_set_feature_common_desc) == 4);

struct device_attr_feature_desc {
  u32 impl_id;

  u32 device_version;

  // bitmap of aq_feature_id: the supported set/get feature subcommands
  u32 supported_features;

  // bitmap of aq_caps_id
  u32 capabilities;

  // Indicates how many bits are used physical address access.
  u32 phys_addr_width;

  // Indicates how many bits are used virtual address access.
  u32 virt_addr_width;

  // unicast MAC address (in Network byte order)
  u8 mac_addr[6];

  u8 reserved7[2];

  u32 max_mtu;
};
static_assert(sizeof(device_attr_feature_desc) == 36);

enum class llq_header_location : u16 {
  // header is in descriptor list
  inline_header = 1,
  // header in a separate ring, implies 16B descriptor list entry
  header_ring = 2,
};

enum class llq_ring_entry_size : u16 {
  size_128b = 1,
  size_192b = 2,
  size_256b = 4,
};

enum class llq_num_descs_before_header : u16 {
  descs_0 = 0,
  descs_1 = 1,
  descs_2 = 2,
  descs_4 = 4,
  descs_8 = 8,
};

// How the descriptors that do not fit before the header are placed in the
// subsequent entries. Relevant only for inline header mode.
enum class llq_stride_ctrl : u16 {
  single_desc_per_entry = 1,
  multiple_descs_per_entry = 2,
};

enum class accel_mode_feat : u32 {
  disable_meta_caching = 0,
  limit_tx_burst = 1,
};

struct accel_mode_get {
  // bit field of accel_mode_feat
  u16 supported_flags;

  // maximum burst size between two doorbells. The size is in bytes
  u16 max_tx_burst_size;
};
static_assert(sizeof(accel_mode_get) == 4);

struct accel_mode_set {
  // bit field of accel_mode_feat
  u16 enabled_flags;

  u16 reserved;
};
static_assert(sizeof(accel_mode_set) == 4);

struct accel_mode_req {
  union {
    u32 raw[2];

    accel_mode_get get;

    accel_mode_set set;
  } u;
};
static_assert(sizeof(accel_mode_req) == 8);

struct feature_llq_desc {
  u32 max_llq_num;

  u32 max_llq_depth;

  // bitfield of llq_header_location the device supports
  u16 header_location_ctrl_supported;

  // the header location the driver selected to use.
  llq_header_location header_location_ctrl_enabled;

  // bitfield of llq_ring_entry_size the device supports: the size of a
  // descriptor list entry (inline header) or of a header ring entry
  u16 entry_size_ctrl_supported;

  // the entry size the driver selected to use.
  llq_ring_entry_size entry_size_ctrl_enabled;

  // bitfield of llq_num_descs_before_header the device supports: descriptors
  // before the header in a packet's first entry. Inline header only
  u16 desc_num_before_header_supported;

  // the number the driver selected to use
  llq_num_descs_before_header desc_num_before_header_enabled;

  // valid only if inline was chosen. bitfield of llq_stride_ctrl
  u16 descriptors_stride_ctrl_supported;

  // the stride control the driver selected to use
  llq_stride_ctrl descriptors_stride_ctrl_enabled;

  // feature version of device resp to either GET/SET commands.
  u8 feature_version;

  // llq_ring_entry_size the device recommends. Used only for GET
  u8 entry_size_recommended;

  // max depth of wide llq, or 0 for N/A
  u16 max_wide_llq_depth;

  // what the driver has to support in order to use accelerated llq
  accel_mode_req accel_mode;
};
static_assert(sizeof(feature_llq_desc) == 36);

struct queue_ext_feature_fields {
  u32 max_tx_sq_num;

  u32 max_tx_cq_num;

  u32 max_rx_sq_num;

  u32 max_rx_cq_num;

  u32 max_tx_sq_depth;

  u32 max_tx_cq_depth;

  u32 max_rx_sq_depth;

  u32 max_rx_cq_depth;

  u32 max_tx_header_size;

  // max descriptors of a single Tx packet, including the meta descriptor
  u16 max_per_packet_tx_descs;

  // max descriptors of a single Rx packet
  u16 max_per_packet_rx_descs;
};
static_assert(sizeof(queue_ext_feature_fields) == 40);

struct queue_feature_desc {
  u32 max_sq_num;

  u32 max_sq_depth;

  u32 max_cq_num;

  u32 max_cq_depth;

  u32 max_legacy_llq_num;

  u32 max_legacy_llq_depth;

  u32 max_header_size;

  // max descriptors of a single Tx packet, including the meta descriptor
  u16 max_packet_tx_descs;

  // max descriptors of a single Rx packet
  u16 max_packet_rx_descs;
};
static_assert(sizeof(queue_feature_desc) == 32);

struct set_feature_mtu_desc {
  // exclude L2
  u32 mtu;
};
static_assert(sizeof(set_feature_mtu_desc) == 4);

struct set_feature_host_attr_desc {
  // host info base address: 4KB of physically contiguous OS memory
  mem_addr os_info_ba;

  // host debug area base address: physically contiguous OS memory
  mem_addr debug_ba;

  u32 debug_area_size;
};
static_assert(sizeof(set_feature_host_attr_desc) == 20);

struct feature_aenq_desc {
  // bitmask for AENQ groups the device can report
  u32 supported_groups;

  // bitmask for AENQ groups to report
  u32 enabled_groups;
};
static_assert(sizeof(feature_aenq_desc) == 8);

struct feature_offload_desc {
  u32 tx;
  static constexpr field<u32> tx_l3_csum_ipv4{0};
  // The checksum field should be initialized with pseudo header checksum
  static constexpr field<u32> tx_l4_ipv4_csum_part{1};
  static constexpr field<u32> tx_l4_ipv4_csum_full{2};
  // The checksum field should be initialized with pseudo header checksum
  static constexpr field<u32> tx_l4_ipv6_csum_part{3};
  static constexpr field<u32> tx_l4_ipv6_csum_full{4};
  static constexpr field<u32> tso_ipv4{5};
  static constexpr field<u32> tso_ipv6{6};
  static constexpr field<u32> tso_ecn{7};

  // Receive side supported stateless offload
  u32 rx_supported;
  // IPv4 checksum
  static constexpr field<u32> rx_l3_csum_ipv4{0};
  // TCP/UDP/IPv4 checksum
  static constexpr field<u32> rx_l4_ipv4_csum{1};
  // TCP/UDP/IPv6 checksum
  static constexpr field<u32> rx_l4_ipv6_csum{2};
  // Hash calculation
  static constexpr field<u32> rx_hash{3};

  u32 rx_enabled;
};
static_assert(sizeof(feature_offload_desc) == 12);

enum class hash_functions : u32 {
  toeplitz = 1,
  crc32 = 2,
};

struct feature_rss_flow_hash_control {
  u32 key_parts;

  u32 reserved;

  u32 key[rss_key_parts];
};
static_assert(sizeof(feature_rss_flow_hash_control) == 48);

struct feature_rss_flow_hash_function {
  u32 supported_func;
  // bitmask of hash_functions
  static constexpr field<u32> funcs{7, 0};

  u32 selected_func;
  // bitmask of hash_functions
  static constexpr field<u32> selected_func_bits{7, 0};

  u32 init_val;
};
static_assert(sizeof(feature_rss_flow_hash_function) == 12);

enum class flow_hash_proto : u32 {
  tcp4 = 0,
  udp4 = 1,
  tcp6 = 2,
  udp6 = 3,
  ip4 = 4,
  ip6 = 5,
  ip4_frag = 6,
  not_ip = 7,
  // TCPv6 with extension header
  tcp6_ex = 8,
  // IPv6 with extension header
  ip6_ex = 9,
};
inline constexpr unsigned rss_proto_num = 16;

enum class flow_hash_fields : u16 {
  // Ethernet Dest Addr
  l2_da = 1 << 0,
  // Ethernet Src Addr
  l2_sa = 1 << 1,
  // ipv4/6 Dest Addr
  l3_da = 1 << 2,
  // ipv4/6 Src Addr
  l3_sa = 1 << 3,
  // tcp/udp Dest Port
  l4_dp = 1 << 4,
  // tcp/udp Src Port
  l4_sp = 1 << 5,
};

struct proto_input {
  // flow hash fields (bitwise according to flow_hash_fields)
  u16 fields;

  u16 reserved2;
};
static_assert(sizeof(proto_input) == 4);

struct feature_rss_hash_control {
  proto_input supported_fields[rss_proto_num];

  proto_input selected_fields[rss_proto_num];

  proto_input reserved2[rss_proto_num];

  proto_input reserved3[rss_proto_num];
};
static_assert(sizeof(feature_rss_hash_control) == 256);

struct feature_rss_flow_hash_input {
  // supported hash input sorting
  u16 supported_input_sort;
  // support swap L3 addresses if DA is smaller than SA
  static constexpr field<u16> l3_sort{1};
  // support swap L4 ports if DP smaller SP
  static constexpr field<u16> l4_sort{2};

  // enabled hash input sorting
  u16 enabled_input_sort;
  // enable swap L3 addresses if DA smaller than SA
  static constexpr field<u16> enable_l3_sort{1};
  // enable swap L4 ports if DP smaller than SP
  static constexpr field<u16> enable_l4_sort{2};
};
static_assert(sizeof(feature_rss_flow_hash_input) == 4);

struct host_info {
  // Host OS type defined as ENA_ADMIN_OS_*
  u32 os_type;

  // os distribution string format
  u8 os_dist_str[128];

  // OS distribution numeric format
  u32 os_dist;

  // kernel version string format
  u8 kernel_ver_str[32];

  // Kernel version numeric format
  u32 kernel_ver;

  u32 driver_version;
  static constexpr field<u32> major{7, 0};
  static constexpr field<u32> minor{15, 8};
  static constexpr field<u32> sub_minor{23, 16};
  static constexpr field<u32> module_type{31, 24};

  // features bitmap
  u32 supported_network_features[2];

  // ENA spec version of driver
  u16 ena_spec_version;

  // ENA device's Bus, Device and Function
  u16 bdf;
  static constexpr field<u16> function{2, 0};
  static constexpr field<u16> device{7, 3};
  static constexpr field<u16> bus{15, 8};

  u16 num_cpus;

  u16 reserved;

  u32 driver_supported_features;
  static constexpr field<u32> rx_offset{1};
  static constexpr field<u32> interrupt_moderation{2};
  static constexpr field<u32> rx_buf_mirroring{3};
  static constexpr field<u32> rss_configurable_function_key{4};
  static constexpr field<u32> rx_page_reuse{6};
  static constexpr field<u32> tx_ipv6_csum_offload{7};
  static constexpr field<u32> phc{8};
  // Reserved: 0, 5, 31:9
};
static_assert(sizeof(host_info) == 196);

struct rss_ind_table_entry {
  u16 cq_idx;

  u16 reserved;
};
static_assert(sizeof(rss_ind_table_entry) == 4);

struct feature_rss_ind_table {
  // min supported table size (2^min_size)
  u16 min_size;

  // max supported table size (2^max_size)
  u16 max_size;

  // table size (2^size)
  u16 size;

  u8 flags;
  // The ENA device supports setting a single RSS table entry
  static constexpr field<u8> one_entry_update{0};

  u8 reserved;

  // index of the inline entry. 0xFFFFFFFF means invalid
  u32 inline_index;

  // updates a single entry, ignored when the control buffer sets the table
  rss_ind_table_entry inline_entry;
};
static_assert(sizeof(feature_rss_ind_table) == 16);

struct feature_intr_moder_desc {
  // interrupt delay granularity in usec
  u16 intr_delay_resolution;

  u16 reserved;
};
static_assert(sizeof(feature_intr_moder_desc) == 4);

struct get_feat_cmd {
  aq_common_desc aq_common_descriptor;

  ctrl_buff_info control_buffer;

  get_set_feature_common_desc feat_common;

  u32 raw[11];
};
static_assert(sizeof(get_feat_cmd) == 64);

struct queue_ext_feature_desc {
  u8 version;

  u8 reserved1[3];

  union {
    queue_ext_feature_fields max_queue_ext;

    u32 raw[10];
  };
};
static_assert(sizeof(queue_ext_feature_desc) == 44);

struct get_feat_resp {
  struct acq_common_desc acq_common_desc;

  union {
    u32 raw[14];

    device_attr_feature_desc dev_attr;

    feature_llq_desc llq;

    queue_feature_desc max_queue;

    queue_ext_feature_desc max_queue_ext;

    feature_aenq_desc aenq;

    feature_offload_desc offload;

    feature_rss_flow_hash_function flow_hash_func;

    feature_rss_ind_table ind_table;

    feature_intr_moder_desc intr_moderation;
  } u;
};
static_assert(sizeof(get_feat_resp) == 64);

struct set_feat_cmd {
  aq_common_desc aq_common_descriptor;

  ctrl_buff_info control_buffer;

  get_set_feature_common_desc feat_common;

  union {
    u32 raw[11];

    set_feature_mtu_desc mtu;

    set_feature_host_attr_desc host_attr;

    feature_aenq_desc aenq;

    feature_rss_flow_hash_function flow_hash_func;

    feature_rss_flow_hash_input flow_hash_input;

    feature_rss_ind_table ind_table;

    feature_llq_desc llq;
  } u;
};
static_assert(sizeof(set_feat_cmd) == 64);

struct set_feat_resp {
  struct acq_common_desc acq_common_desc;

  union {
    u32 raw[14];
  } u;
};
static_assert(sizeof(set_feat_resp) == 64);

// asynchronous event notification groups
enum class aenq_group : u16 {
  link_change = 0,
  fatal_error = 1,
  warning = 2,
  notification = 3,
  keep_alive = 4,
  refresh_capabilities = 5,
  conf_notifications = 6,
  device_request_reset = 7,
};

struct aenq_common_desc {
  aenq_group group;

  u16 syndrome;

  u8 flags;
  static constexpr field<u8> phase{0};
  // Reserved: 7:1 (MBZ)

  u8 reserved1[3];

  u32 timestamp_low;

  u32 timestamp_high;
};
static_assert(sizeof(aenq_common_desc) == 16);

struct aenq_entry {
  struct aenq_common_desc aenq_common_desc;

  // command specific inline data
  u32 inline_data_w4[12];
};
static_assert(sizeof(aenq_entry) == 64);

struct aenq_link_change_desc {
  struct aenq_common_desc aenq_common_desc;

  u32 flags;
  static constexpr field<u32> link_status{0};
};
static_assert(sizeof(aenq_link_change_desc) == 20);

struct aenq_conf_notifications_desc {
  struct aenq_common_desc aenq_common_desc;

  u64 notifications_bitmap;

  u64 reserved;
};
static_assert(sizeof(aenq_conf_notifications_desc) == 32);

struct ena_mmio_req_read_less_resp {
  u16 req_id;

  u16 reg_off;

  // value is valid when poll is cleared
  u32 reg_val;
};
static_assert(sizeof(ena_mmio_req_read_less_resp) == 8);

// The enums whose enumerators are the bits of a bitmap.
template <class E>
concept bitmap_enum =
    std::same_as<E, llq_header_location> ||
    std::same_as<E, llq_ring_entry_size> ||
    std::same_as<E, llq_num_descs_before_header> ||
    std::same_as<E, llq_stride_ctrl> || std::same_as<E, flow_hash_fields>;

// A bitmap of such enumerators is the plain integer of the device's layout.
template <bitmap_enum E>
constexpr std::underlying_type_t<E> operator|(E a, E b) {
  return to_underlying(a) | to_underlying(b);
}
template <bitmap_enum E>
constexpr std::underlying_type_t<E> operator|(std::underlying_type_t<E> a,
                                              E b) {
  return a | to_underlying(b);
}
template <bitmap_enum E>
constexpr std::underlying_type_t<E> operator&(std::underlying_type_t<E> a,
                                              E b) {
  return a & to_underlying(b);
}

} // namespace ena::admin
