/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "ena_defs.hh"
#include "processor.hh"

namespace ena {

// Tx queues use LLQ entries of this layout only:
// [meta desc][tx desc][pushed header].
// A send with more than one buffer behind the pushed header continues in
// entries that hold tx descs only.
inline constexpr unsigned llq_entry_size = 256;
inline constexpr unsigned llq_descs_before_header = 2;
inline constexpr unsigned llq_header_size =
    llq_entry_size - llq_descs_before_header * sizeof(ena_eth_io_tx_desc);
inline constexpr unsigned llq_descs_per_entry =
    llq_entry_size / sizeof(ena_eth_io_tx_desc);

// LLQ entries of a send with `nr_bufs` buffers behind the pushed header. The
// first tx desc shares its entry with the header.
constexpr unsigned llq_entries(unsigned nr_bufs) {
  const unsigned rest = nr_bufs ? nr_bufs - 1 : 0;
  return 1 + (rest + llq_descs_per_entry - 1) / llq_descs_per_entry;
}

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
  // The device's index of the queue: what destroys it and what the RSS
  // table names it by.
  u16 idx = 0;

  // One entry of the ring stays unused.
  u16 free() const { return tail.depth - 1 - u16(tail.idx - next_to_comp); }
  bool full() const { return free() == 0; }
  // The entries of completed requests can be used again.
  void release(u16 entries) { next_to_comp += entries; }
};

struct tx_queue : sq {
  u8 *llq;
  u16 max_burst = 0;
  // A header that spans segments is gathered here before it is pushed.
  std::array<u8, llq_header_size> push_buf;

  volatile u64 *entry() const {
    return reinterpret_cast<volatile u64 *>(llq + size_t(tail.slot()) *
                                                      llq_entry_size);
  }

  void kick() {
    processor::store_barrier();
    *db = tail.idx;
  }
};

struct rx_queue : sq {
  ena_eth_io_rx_desc *ring;

  void kick() {
    processor::store_barrier();
    *db = tail.idx;
  }
};

// The phase bit of each completion format.
inline u8 phase(const volatile ena_eth_io_tx_cdesc &d) {
  return d.flags & ENA_ETH_IO_TX_CDESC_PHASE_MASK;
}

inline u8 phase(const volatile ena_eth_io_rx_cdesc_base &d) {
  return ENA_FIELD_GET(d.status, ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK,
                       ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT);
}

template <class Cdesc>
concept completion_desc = requires(const volatile Cdesc &d) {
  { phase(d) } -> std::same_as<u8>;
};

template <completion_desc Cdesc> struct cq {
  const Cdesc *ring;
  ring_pos head;
  // The device's index of the queue.
  u16 idx = 0;

  const Cdesc *next() const {
    const Cdesc *entry = &ring[head.slot()];

    if (phase(*entry) != head.phase)
      return nullptr;
    // The rest of the entry is only valid once the phase bit is.
    processor::load_barrier();
    return entry;
  }
};

using send_cq = cq<ena_eth_io_tx_cdesc>;
using recv_cq = cq<ena_eth_io_rx_cdesc_base>;

// The protocol indices of the descriptors.
enum class l3_type : u64 {
  unknown = ENA_ETH_IO_L3_PROTO_UNKNOWN,
  ipv4 = ENA_ETH_IO_L3_PROTO_IPV4,
  ipv6 = ENA_ETH_IO_L3_PROTO_IPV6,
};

enum class l4_type : u64 {
  unknown = ENA_ETH_IO_L4_PROTO_UNKNOWN,
  tcp = ENA_ETH_IO_L4_PROTO_TCP,
  udp = ENA_ETH_IO_L4_PROTO_UDP,
};

// Offload metadata of a send. Each field is as wide as the descriptor field
// it is written to.
struct tx_meta {
  u64 l3_csum : field_bits(ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK);
  u64 l4_csum : field_bits(ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK);
  u64 tso : field_bits(ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
  u64 df : field_bits(ENA_ETH_IO_TX_DESC_DF_MASK);
  l3_type l3_proto : field_bits(ENA_ETH_IO_TX_DESC_L3_PROTO_IDX_MASK);
  l4_type l4_proto : field_bits(ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_MASK);
  u64 l3_hdr_off : field_bits(ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_MASK);
  u64 l3_hdr_len : field_bits(ENA_ETH_IO_TX_META_DESC_L3_HDR_LEN_MASK);
  u64 l4_hdr_len_words
      : field_bits(ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_MASK);
  u64 mss : mss_lo_bits + field_bits(ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK);
};
static_assert(sizeof(tx_meta) == sizeof(u64));

struct sge {
  uint64_t paddr;
  const u8 *buf;
  uint64_t len;
};

struct send_wr {
  static constexpr unsigned kMaxSGLLen = 4;
  u16 id; // echoed as req_id in the Tx completion
  std::array<sge, kMaxSGLLen> sgl;
  uint16_t sgl_len;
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

  l3_type l3_proto() const {
    return l3_type(status & ENA_ETH_IO_RX_CDESC_BASE_L3_PROTO_IDX_MASK);
  }
  l4_type l4_proto() const {
    return l4_type(ENA_FIELD_GET(status,
                                 ENA_ETH_IO_RX_CDESC_BASE_L4_PROTO_IDX_MASK,
                                 ENA_ETH_IO_RX_CDESC_BASE_L4_PROTO_IDX_SHIFT));
  }
  bool l3_csum_err() const {
    return status & ENA_ETH_IO_RX_CDESC_BASE_L3_CSUM_ERR_MASK;
  }
  // Meaningful only if l4_csum_checked().
  bool l4_csum_err() const {
    return status & ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_ERR_MASK;
  }
  bool l4_csum_checked() const {
    return status & ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK;
  }
  bool ipv4_frag() const {
    return status & ENA_ETH_IO_RX_CDESC_BASE_IPV4_FRAG_MASK;
  }
};

// A part of a send the device reads from memory.
struct tx_buf {
  u64 paddr;
  u32 len;
};

// How a send goes out: its first push_len bytes are copied into the LLQ
// entry, one tx desc points at each buffer behind them.
struct tx_map {
  u32 push_len;
  unsigned nr_bufs = 0;
  std::array<tx_buf, send_wr::kMaxSGLLen> bufs;
};

inline tx_map map_send(const send_wr &wr) {
  const std::span sgl{wr.sgl.data(), wr.sgl_len};
  u64 len = 0;

  for (const sge &seg : sgl)
    len += seg.len;

  tx_map map{.push_len = u32(std::min<u64>(len, llq_header_size))};
  u64 pushed = map.push_len;

  for (const sge &seg : sgl) {
    // Nothing of this segment is left behind the header.
    if (pushed >= seg.len) {
      pushed -= seg.len;
      continue;
    }
    map.bufs[map.nr_bufs++] = {seg.paddr + pushed, u32(seg.len - pushed)};
    pushed = 0;
  }
  return map;
}

// LLQ entries a send occupies until the caller releases them.
inline unsigned llq_entries(const send_wr &wr) {
  return llq_entries(map_send(wr).nr_bufs);
}

inline void set_buf(ena_eth_io_tx_desc &desc, const tx_buf &buf) {
  desc.len_ctrl |= buf.len & ENA_ETH_IO_TX_DESC_LENGTH_MASK;
  desc.buff_addr_lo = u32(buf.paddr);
  desc.buff_addr_hi_hdr_sz |=
      u32(buf.paddr >> 32) & ENA_ETH_IO_TX_DESC_ADDR_HI_MASK;
}

// Copies whole 64-bit words into an LLQ entry, in ascending order.
inline volatile u64 *put_words(volatile u64 *entry, const void *src,
                               unsigned words) {
  u64 value;

  for (unsigned word = 0; word < words; word++) {
    memcpy(&value, static_cast<const u8 *>(src) + word * sizeof(u64),
           sizeof(u64));
    *entry++ = value;
  }
  return entry;
}

// Writes the LLQ entries of a send and moves the tail behind them.
inline void write_send(tx_queue &q, const send_wr &wr, const tx_map &map) {
  struct {
    ena_eth_io_tx_meta_desc meta;
    ena_eth_io_tx_desc desc;
  } descs{};
  static_assert(sizeof(descs) + llq_header_size == llq_entry_size);
  constexpr unsigned desc_words = sizeof(descs) / sizeof(u64);
  constexpr unsigned entry_words = llq_entry_size / sizeof(u64);
  const sge &first = wr.sgl.front();
  const u32 push_len = map.push_len;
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

  descs.desc.len_ctrl = ENA_FIELD_PREP(u32(wr.id) >> req_id_lo_bits,
                                       ENA_ETH_IO_TX_DESC_REQ_ID_HI_MASK,
                                       ENA_ETH_IO_TX_DESC_REQ_ID_HI_SHIFT) |
                        ENA_FIELD_PREP(phase, ENA_ETH_IO_TX_DESC_PHASE_MASK,
                                       ENA_ETH_IO_TX_DESC_PHASE_SHIFT) |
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
  if (map.nr_bufs)
    set_buf(descs.desc, map.bufs[0]);
  if (map.nr_bufs <= 1)
    descs.desc.len_ctrl |= ENA_ETH_IO_TX_DESC_LAST_MASK;

  const u8 *hdr = first.buf;

  if (push_len > first.len) {
    u32 off = 0;

    for (const sge *seg = &first; off < push_len; seg++) {
      const u32 part = u32(std::min<u64>(seg->len, push_len - off));

      memcpy(q.push_buf.data() + off, seg->buf, part);
      off += part;
    }
    hdr = q.push_buf.data();
  }

  // https://mail-archive.com/dev@dpdk.org/msg345333.html
  processor::store_barrier();

  volatile u64 *entry = q.entry();
  volatile u64 *const end = entry + entry_words;

  entry = put_words(entry, &descs, desc_words);
  entry = put_words(entry, hdr, push_len / sizeof(u64));
  if (const u32 tail_len = push_len % sizeof(u64)) {
    u64 value = 0;

    memcpy(&value, hdr + push_len - tail_len, tail_len);
    *entry++ = value;
  }
  while (entry < end)
    *entry++ = 0;
  q.tail.advance();

  // The tx descs that did not fit in front of the header.
  for (unsigned buf = 1; buf < map.nr_bufs; q.tail.advance()) {
    std::array<ena_eth_io_tx_desc, llq_descs_per_entry> line{};

    for (unsigned i = 0; i < line.size() && buf < map.nr_bufs; i++, buf++) {
      line[i].len_ctrl =
          ENA_FIELD_PREP(u32(q.tail.phase), ENA_ETH_IO_TX_DESC_PHASE_MASK,
                         ENA_ETH_IO_TX_DESC_PHASE_SHIFT);
      set_buf(line[i], map.bufs[buf]);
      if (buf == map.nr_bufs - 1)
        line[i].len_ctrl |= ENA_ETH_IO_TX_DESC_LAST_MASK;
    }
    put_words(q.entry(), line.data(), entry_words);
  }
}

// A send is taken with all its LLQ entries or not at all.
inline size_t post_send(tx_queue &q, std::span<const send_wr> wrs) {
  size_t nr = 0;
  unsigned pending = 0;

  for (; nr < wrs.size(); nr++) {
    const send_wr &wr = wrs[nr];
    assert(wr.sgl_len <= send_wr::kMaxSGLLen);
    const tx_map map = map_send(wr);
    const unsigned entries = llq_entries(map.nr_bufs);

    if (q.free() < entries)
      break;
    // The entries of one send are not split by a doorbell.
    if (q.max_burst && pending + entries > q.max_burst) {
      q.kick();
      pending = 0;
    }
    write_send(q, wr, map);
    pending += entries;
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

// Returns completions only: the caller releases the LLQ entries of each
// completed send, llq_entries() of its request, with tx_queue::release().
inline size_t poll_send_cq(send_cq &c, std::span<send_wc> wc) {
  send_cq cur = c;
  size_t nr = 0;

  for (const ena_eth_io_tx_cdesc *d; nr < wc.size() && (d = cur.next());
       cur.head.advance())
    wc[nr++] = {.id = d->req_id, .status = d->status};
  c.head = cur.head;
  return nr;
}

inline size_t poll_recv_cq(recv_cq &c, sq &q, std::span<recv_wc> wc) {
  constexpr u32 whole_packet =
      ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK | ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK;
  recv_cq cur = c;
  size_t nr = 0;

  for (const ena_eth_io_rx_cdesc_base *entry;
       nr < wc.size() && (entry = cur.next()); cur.head.advance()) {
    const ena_eth_io_rx_cdesc_base d = *entry;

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
