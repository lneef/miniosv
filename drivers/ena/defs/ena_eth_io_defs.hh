/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#pragma once

// The descriptors of the IO queues and the registers of a queue.

#include "ena_common_defs.hh"

namespace ena::eth_io {

enum class l3_proto_index : u32 {
  unknown = 0,
  ipv4 = 8,
  ipv6 = 11,
  fcoe = 21,
  roce = 22,
};

enum class l4_proto_index : u32 {
  unknown = 0,
  tcp = 12,
  udp = 13,
  routeable_roce = 23,
};

struct tx_desc {
  u32 len_ctrl;
  // Buffer length in bytes, with the trailers the ENA updates (CRC, GMAC),
  // without the pushed header and the 4-byte 802.3 Ethernet FCS
  static constexpr field<u32> length{15, 0};
  // Request ID[15:10]
  static constexpr field<u32> req_id_hi{21, 16};
  // MBZ
  static constexpr field<u32> meta_desc{23};
  static constexpr field<u32> phase{24};
  // Indicates first descriptor in transaction
  static constexpr field<u32> first{26};
  // Indicates last descriptor in transaction
  static constexpr field<u32> last{27};
  // Post a completion after the packet is transmitted. First descriptor only
  static constexpr field<u32> comp_req{28};
  // Reserved: 22 (MBZ), 25 (MBZ), 30:29 (MBZ), 31 (MBZ)

  u32 meta_ctrl;
  // L3 protocol. This field required when l3_csum_en,l3_csum or tso_en are set.
  static constexpr field<u32> l3_proto_idx{3, 0};
  // IPv4 DF: 0 if the packet is IPv4 and its header's DF flag is 0, else 1
  static constexpr field<u32> df{4};
  // Enable TSO, For TCP only.
  static constexpr field<u32> tso_en{7};
  // L4 protocol. This field need to be set when l4_csum_en or tso_en are set.
  static constexpr field<u32> l4_proto_idx{12, 8};
  // enable IPv4 header checksum.
  static constexpr field<u32> l3_csum_en{13};
  // enable TCP/UDP checksum.
  static constexpr field<u32> l4_csum_en{14};
  // the controller does not append the 802.3 Ethernet FCS to the packet
  static constexpr field<u32> ethernet_fcs_dis{15};
  // 0: the ENA sums the pseudo-header too, its Destination Address taken from
  // the L3 header. 1: the L4 checksum field holds that sum, for TSO without
  // the TCP length. To be used for IPv6 packets with Routing Headers
  static constexpr field<u32> l4_csum_partial{17};
  // Request ID[9:0]
  static constexpr field<u32> req_id_lo{31, 22};
  // Reserved: 6:5, 16, 20:18 (MBZ), 21 (MBZ)

  u32 buff_addr_lo;

  // address high and header size
  u32 buff_addr_hi_hdr_sz;
  // Buffer Pointer[47:32]
  static constexpr field<u32> addr_hi{15, 0};
  // LLQ: the bytes written to the headers' memory. Normal queue: L4 header
  // offset + size (without options) if a TCP/UDP packet is longer than
  // max_header_size, otherwise 0. Never more than max_header_size
  static constexpr field<u32> header_length{31, 24};
  // Reserved: 23:16
};
static_assert(sizeof(tx_desc) == 16);

struct tx_meta_desc {
  u32 len_ctrl;
  // Request ID[9:0]
  static constexpr field<u32> req_id_lo{9, 0};
  // offset fields in word2, MSS high in word 0 and word 3 [31:24] are valid
  static constexpr field<u32> ext_valid{14};
  static constexpr field<u32> mss_hi{19, 16};
  // 0: Tx Metadata Descriptor, 1: Extended Metadata Descriptor
  static constexpr field<u32> eth_meta_type{20};
  // Store extended metadata in queue cache
  static constexpr field<u32> meta_store{21};
  // MBO
  static constexpr field<u32> meta_desc{23};
  static constexpr field<u32> phase{24};
  // Indicates first descriptor in transaction
  static constexpr field<u32> first{26};
  // Indicates last descriptor in transaction
  static constexpr field<u32> last{27};
  // Post a completion after the packet is transmitted. First descriptor only
  static constexpr field<u32> comp_req{28};
  // Reserved: 13:10 (MBZ), 15, 22 (MBZ), 25 (MBZ), 31:29 (MBZ)

  u32 word1;
  static constexpr field<u32> req_id_hi{5, 0};
  // Reserved: 31:6 (MBZ)

  u32 word2;
  static constexpr field<u32> l3_hdr_len{7, 0};
  static constexpr field<u32> l3_hdr_off{15, 8};
  // L4 header length in words. The L4 header is assumed to follow the L3
  // header, at l3_hdr_off+l3_hdr_len
  static constexpr field<u32> l4_hdr_len_in_words{21, 16};
  static constexpr field<u32> mss_lo{31, 22};

  u32 reserved;
};
static_assert(sizeof(tx_meta_desc) == 16);

struct tx_cdesc {
  // Request ID[15:0]
  u16 req_id;

  u8 status;

  u8 flags;
  static constexpr field<u8> phase{0};
  // MBZ
  static constexpr field<u8> mbz6{7, 6};
  // Reserved: 5:1

  u16 sub_qid;

  u16 sq_head_idx;
};
static_assert(sizeof(tx_cdesc) == 8);

struct rx_desc {
  // In bytes. 0 means 64KB
  u16 length;

  // MBZ
  u8 reserved2;

  u8 ctrl;
  static constexpr field<u8> phase{0};
  // Indicates first descriptor in transaction
  static constexpr field<u8> first{2};
  // Indicates last descriptor in transaction
  static constexpr field<u8> last{3};
  static constexpr field<u8> comp_req{4};
  // Reserved: 1 (MBZ), 5 (MBO), 7:6 (MBZ)

  u16 req_id;

  // MBZ
  u16 reserved6;

  u32 buff_addr_lo;

  u16 buff_addr_hi;

  // MBZ
  u16 reserved16_w3;
};
static_assert(sizeof(rx_desc) == 16);

// 4-word format. The ethernet parsing information is valid only with last=1
struct rx_cdesc_base {
  u32 status;
  static constexpr field<u32> l3_proto_idx{4, 0};
  static constexpr field<u32> src_vlan_cnt{6, 5};
  // MBZ
  static constexpr field<u32> mbz7{7};
  static constexpr field<u32> l4_proto_idx{12, 8};
  // L3 checksum error detected or checksum not validated. Valid only when
  // l3_proto_idx indicates IPv4
  static constexpr field<u32> l3_csum_err{13};
  // L4 checksum error detected or checksum not validated. Valid only for
  // TCP/UDP (l4_proto_idx) without ipv4_frag and with l4_csum_checked
  static constexpr field<u32> l4_csum_err{14};
  // Indicates IPv4 fragmented packet
  static constexpr field<u32> ipv4_frag{15};
  // L4 checksum was verified (OK or error). Cleared: its status is unknown
  static constexpr field<u32> l4_csum_checked{16};
  // MBZ
  static constexpr field<u32> mbz17{17};
  static constexpr field<u32> phase{24};
  // second checksum engine result
  static constexpr field<u32> l3_csum2{25};
  // Indicates first descriptor in transaction
  static constexpr field<u32> first{26};
  // Indicates last descriptor in transaction
  static constexpr field<u32> last{27};
  // 0: Metadata descriptor. 1: Buffer Descriptor was used
  static constexpr field<u32> buffer{30};
  // Reserved: 23:18, 29:28, 31

  u16 length;

  u16 req_id;

  // 32-bit hash result
  u32 hash;

  u16 sub_qid;

  u8 offset;

  u8 reserved;
};
static_assert(sizeof(rx_cdesc_base) == 16);

struct intr_reg {
  u32 intr_control;
  static constexpr field<u32> rx_intr_delay{14, 0};
  static constexpr field<u32> tx_intr_delay{29, 15};
  static constexpr field<u32> intr_unmask{30};
  // 0 - moderation updated, 1 - moderation not updated
  static constexpr field<u32> no_moderation_update{31};
};
static_assert(sizeof(intr_reg) == 4);

} // namespace ena::eth_io
