/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <span>

#include <osv/barrier.hh>

#include "base/ena_plat.h"

namespace ena {

// Tx queues use LLQ entries of this layout only:
// [meta desc][tx desc][pushed header].
inline constexpr unsigned llq_entry_size = 256;
inline constexpr unsigned llq_descs_before_header = 2;
inline constexpr unsigned llq_header_size =
    llq_entry_size - llq_descs_before_header * sizeof(ena_eth_io_tx_desc);

constexpr unsigned field_bits(u32 mask) { return std::popcount(mask); }

inline constexpr unsigned req_id_lo_bits =
    field_bits(ENA_ETH_IO_TX_DESC_REQ_ID_LO_MASK);
inline constexpr unsigned mss_lo_bits =
    field_bits(ENA_ETH_IO_TX_META_DESC_MSS_LO_MASK);

struct ring_pos {
  u16 depth; // entries, power of two
  u16 idx = 0;
  u8 phase = 1;

  u16 slot() const { return idx & (depth - 1); }
  void advance() {
    if ((++idx & (depth - 1)) == 0)
      phase ^= 1;
  }
};

struct sq {
  volatile u32 *db;
  ring_pos tail;
  u16 next_to_comp = 0;

  bool full() const { return u16(tail.idx - next_to_comp) >= tail.depth - 1; }
};

struct tx_queue : sq {
  u8 *llq;
  u16 max_burst = 0;

  void kick() {
    asm volatile("sfence");
    barrier();
    *db = tail.idx;
  }
};

struct rx_queue : sq {
  ena_eth_io_rx_desc *ring;

  void kick() {
    barrier();
    *ab = tail.idx;
  }
  using sq::kick;
};

// Both completion formats keep the phase bit in the same place.
static_assert(offsetof(ena_eth_io_rx_cdesc_base, status) == 0);
static_assert(ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT ==
              8 * offsetof(ena_eth_io_tx_cdesc, flags));

struct cq {
  const u8 *ring;
  u16 entry_size;
  ring_pos head;

  const u8 *next() const {
    const u8 *entry = ring + size_t(head.slot()) * entry_size;
    const u8 flags = *static_cast<const volatile u8 *>(
        entry + offsetof(ena_eth_io_tx_cdesc, flags));
    if ((flags & ENA_ETH_IO_TX_CDESC_PHASE_MASK) != head.phase)
      return nullptr;
    barrier();
    return entry;
  }
};

// Offload metadata of a send. Each field is as wide as the descriptor field
// it is written to.
struct tx_meta {
  u64 l3_csum : field_bits(ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK);
  u64 l4_csum : field_bits(ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK);
  u64 tso : field_bits(ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
  u64 df : field_bits(ENA_ETH_IO_TX_DESC_DF_MASK);
  // ena_eth_io_l3_proto_index
  u64 l3_proto : field_bits(ENA_ETH_IO_TX_DESC_L3_PROTO_IDX_MASK);
  // ena_eth_io_l4_proto_index
  u64 l4_proto : field_bits(ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_MASK);
  u64 l3_hdr_off : field_bits(ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_MASK);
  u64 l3_hdr_len : field_bits(ENA_ETH_IO_TX_META_DESC_L3_HDR_LEN_MASK);
  u64 l4_hdr_len_words
      : field_bits(ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_MASK);
  u64 mss : mss_lo_bits + field_bits(ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK);
};
static_assert(sizeof(tx_meta) == sizeof(u64));

struct send_wr {
  u16 id; // echoed as req_id in the Tx completion
  std::span<const u8> data;
  u64 paddr; // physical address of data
  tx_meta meta{};
};

struct recv_wr {
  u16 id; // echoed as req_id in the Rx completion of this buffer
  u16 len;
  u64 paddr;
};

struct send_wc {
  u16 id;
  u8 status;
};

struct recv_wc {
  u16 id;
  u16 len;
  u8 offset;  // start of the packet in the buffer
  u32 status; // ena_eth_io_rx_cdesc_base::status
};

// Writes the LLQ entry
inline void write_send(const tx_queue &q, const send_wr &wr) {
  struct {
    ena_eth_io_tx_meta_desc meta;
    ena_eth_io_tx_desc desc;
  } descs{};
  static_assert(sizeof(descs) + llq_header_size == llq_entry_size);
  constexpr unsigned desc_words = sizeof(descs) / sizeof(u64);
  constexpr unsigned entry_words = llq_entry_size / sizeof(u64);

  const u32 len = u32(wr.data.size());
  const u32 push_len = std::min<u32>(len, llq_header_size);
  const u32 rest_len = len - push_len;
  const u32 phase = q.tail.phase;
  const tx_meta &meta = wr.meta;

  descs.meta.len_ctrl =
      ENA_ETH_IO_TX_META_DESC_META_DESC_MASK |
      ENA_ETH_IO_TX_META_DESC_EXT_VALID_MASK |
      ENA_ETH_IO_TX_META_DESC_ETH_META_TYPE_MASK |
      ENA_ETH_IO_TX_META_DESC_META_STORE_MASK |
      ENA_ETH_IO_TX_META_DESC_FIRST_MASK |
      ENA_FIELD_PREP(phase, ENA_ETH_IO_TX_META_DESC_PHASE_MASK,
                     ENA_ETH_IO_TX_META_DESC_PHASE_SHIFT) |
      ENA_FIELD_PREP(u32(meta.mss) >> mss_lo_bits,
                     ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK,
                     ENA_ETH_IO_TX_META_DESC_MSS_HI_SHIFT);
  descs.meta.word2 =
      (u32(meta.l3_hdr_len) & ENA_ETH_IO_TX_META_DESC_L3_HDR_LEN_MASK) |
      ENA_FIELD_PREP(u32(meta.l3_hdr_off),
                     ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_MASK,
                     ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_SHIFT) |
      ENA_FIELD_PREP(u32(meta.l4_hdr_len_words),
                     ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_MASK,
                     ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_SHIFT) |
      ENA_FIELD_PREP(u32(meta.mss), ENA_ETH_IO_TX_META_DESC_MSS_LO_MASK,
                     ENA_ETH_IO_TX_META_DESC_MSS_LO_SHIFT);

  descs.desc.len_ctrl = (rest_len & ENA_ETH_IO_TX_DESC_LENGTH_MASK) |
                        ENA_FIELD_PREP(u32(wr.id) >> req_id_lo_bits,
                                       ENA_ETH_IO_TX_DESC_REQ_ID_HI_MASK,
                                       ENA_ETH_IO_TX_DESC_REQ_ID_HI_SHIFT) |
                        ENA_FIELD_PREP(phase, ENA_ETH_IO_TX_DESC_PHASE_MASK,
                                       ENA_ETH_IO_TX_DESC_PHASE_SHIFT) |
                        ENA_ETH_IO_TX_DESC_LAST_MASK |
                        ENA_ETH_IO_TX_DESC_COMP_REQ_MASK;
  descs.desc.meta_ctrl =
      ENA_FIELD_PREP(u32(wr.id), ENA_ETH_IO_TX_DESC_REQ_ID_LO_MASK,
                     ENA_ETH_IO_TX_DESC_REQ_ID_LO_SHIFT) |
      (u32(meta.l3_proto) & ENA_ETH_IO_TX_DESC_L3_PROTO_IDX_MASK) |
      ENA_FIELD_PREP(u32(meta.l4_proto), ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_MASK,
                     ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_SHIFT) |
      ENA_FIELD_PREP(u32(meta.l3_csum), ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK,
                     ENA_ETH_IO_TX_DESC_L3_CSUM_EN_SHIFT) |
      ENA_FIELD_PREP(u32(meta.l4_csum), ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK,
                     ENA_ETH_IO_TX_DESC_L4_CSUM_EN_SHIFT) |
      ENA_FIELD_PREP(u32(meta.tso), ENA_ETH_IO_TX_DESC_TSO_EN_MASK,
                     ENA_ETH_IO_TX_DESC_TSO_EN_SHIFT) |
      ENA_FIELD_PREP(u32(meta.df), ENA_ETH_IO_TX_DESC_DF_MASK,
                     ENA_ETH_IO_TX_DESC_DF_SHIFT);
  descs.desc.buff_addr_hi_hdr_sz =
      ENA_FIELD_PREP(push_len, ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK,
                     ENA_ETH_IO_TX_DESC_HEADER_LENGTH_SHIFT);
  if (rest_len) {
    const u64 rest = wr.paddr + push_len;
    descs.desc.buff_addr_lo = u32(rest);
    descs.desc.buff_addr_hi_hdr_sz |=
        u32(rest >> 32) & ENA_ETH_IO_TX_DESC_ADDR_HI_MASK;
  }

  auto *entry = reinterpret_cast<volatile u64 *>(q.llq + size_t(q.tail.slot()) *
                                                             llq_entry_size);
  const u8 *hdr = wr.data.data();
  unsigned word = 0;
  u64 value;

  for (; word < desc_words; word++) {
    memcpy(&value, reinterpret_cast<const u8 *>(&descs) + word * sizeof(u64),
           sizeof(u64));
    entry[word] = value;
  }
  for (u32 off = 0; off + sizeof(u64) <= push_len; off += sizeof(u64)) {
    memcpy(&value, hdr + off, sizeof(u64));
    entry[word++] = value;
  }
  if (const u32 tail_len = push_len % sizeof(u64)) {
    value = 0;
    memcpy(&value, hdr + push_len - tail_len, tail_len);
    entry[word++] = value;
  }
  for (; word < entry_words; word++)
    entry[word] = 0;
}

inline size_t post_send(tx_queue &q, std::span<const send_wr> wrs) {
  size_t nr = 0;
  unsigned pending = 0;

  for (; nr < wrs.size() && !q.full(); nr++) {
    write_send(q, wrs[nr]);
    q.tail.advance();
    if (++pending == q.max_burst) {
      q.kick();
      pending = 0;
    }
  }
  if (pending)
    q.kick();
  return nr;
}

inline size_t post_recv(rx_queue &q, std::span<const recv_wr> wrs) {
  size_t nr = 0;

  for (; nr < wrs.size() && !q.full(); nr++) {
    const recv_wr &wr = wrs[nr];
    q.ring[q.tail.slot()] = {
        .length = wr.len,
        .ctrl =
            u8(ENA_ETH_IO_RX_DESC_FIRST_MASK | ENA_ETH_IO_RX_DESC_LAST_MASK |
               ENA_ETH_IO_RX_DESC_COMP_REQ_MASK |
               (q.tail.phase & ENA_ETH_IO_RX_DESC_PHASE_MASK)),
        .req_id = wr.id,
        .buff_addr_lo = u32(wr.paddr),
        .buff_addr_hi = u16(wr.paddr >> 32),
    };
    q.tail.advance();
  }
  if (nr)
    q.kick();
  return nr;
}

inline size_t poll_send_cq(cq &c, sq &q, std::span<send_wc> wc) {
  cq cur = c;
  size_t nr = 0;

  for (const u8 *entry; nr < wc.size() && (entry = cur.next());
       cur.head.advance()) {
    ena_eth_io_tx_cdesc d;
    memcpy(&d, entry, sizeof(d));
    wc[nr++] = {.id = d.req_id, .status = d.status};
  }
  c.head = cur.head;
  q.next_to_comp += nr;
  return nr;
}

inline size_t poll_recv_cq(cq &c, sq &q, std::span<recv_wc> wc) {
  constexpr u32 whole_packet =
      ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK | ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK;
  cq cur = c;
  size_t nr = 0;

  for (const u8 *entry; nr < wc.size() && (entry = cur.next());
       cur.head.advance()) {
    ena_eth_io_rx_cdesc_base d;
    memcpy(&d, entry, sizeof(d));
    assert((d.status & whole_packet) == whole_packet);
    wc[nr++] = {.id = d.req_id,
                .len = d.length,
                .offset = d.offset,
                .status = d.status};
  }
  c.head = cur.head;
  q.next_to_comp += nr;
  return nr;
}

} // namespace ena
