/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "defs/ena_defs.hh"
#include "processor.hh"

namespace ena {

// The only LLQ entry layout: [meta desc][tx desc][pushed header]. Further
// buffers of a send continue in entries that hold tx descs only.
inline constexpr unsigned llq_entry_size = 256;
inline constexpr unsigned llq_descs_before_header = 2;
inline constexpr unsigned llq_header_size =
    llq_entry_size - llq_descs_before_header * sizeof(eth_io::tx_desc);
inline constexpr unsigned llq_descs_per_entry =
    llq_entry_size / sizeof(eth_io::tx_desc);

// LLQ entries of a send with `nr_bufs` buffers behind the pushed header.
constexpr unsigned llq_entries(unsigned nr_bufs) {
  // The first tx desc shares its entry with the header.
  const unsigned rest = nr_bufs ? nr_bufs - 1 : 0;
  return 1 + (rest + llq_descs_per_entry - 1) / llq_descs_per_entry;
}

inline constexpr unsigned req_id_lo_bits = eth_io::tx_desc::req_id_lo.width;
inline constexpr unsigned mss_lo_bits = eth_io::tx_meta_desc::mss_lo.width;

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
  // The device's index of the queue, used to destroy it and in the RSS table.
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
  eth_io::rx_desc *ring;

  void kick() {
    processor::store_barrier();
    *db = tail.idx;
  }
};

// The phase bit of each completion format.
inline u8 phase(const volatile eth_io::tx_cdesc &d) {
  return d.flags & eth_io::tx_cdesc::phase.mask;
}

inline u8 phase(const volatile eth_io::rx_cdesc_base &d) {
  return eth_io::rx_cdesc_base::phase.get(d.status);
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

using send_cq = cq<eth_io::tx_cdesc>;
using recv_cq = cq<eth_io::rx_cdesc_base>;

// The protocol indices of the descriptors.
enum class l3_type : u64 {
  unknown = to_underlying(eth_io::l3_proto_index::unknown),
  ipv4 = to_underlying(eth_io::l3_proto_index::ipv4),
  ipv6 = to_underlying(eth_io::l3_proto_index::ipv6),
};

enum class l4_type : u64 {
  unknown = to_underlying(eth_io::l4_proto_index::unknown),
  tcp = to_underlying(eth_io::l4_proto_index::tcp),
  udp = to_underlying(eth_io::l4_proto_index::udp),
};

// Offload metadata of a send, each field as wide as its descriptor field.
struct tx_meta {
  u64 l3_csum : eth_io::tx_desc::l3_csum_en.width;
  u64 l4_csum : eth_io::tx_desc::l4_csum_en.width;
  u64 tso : eth_io::tx_desc::tso_en.width;
  u64 df : eth_io::tx_desc::df.width;
  l3_type l3_proto : eth_io::tx_desc::l3_proto_idx.width;
  l4_type l4_proto : eth_io::tx_desc::l4_proto_idx.width;
  u64 l3_hdr_off : eth_io::tx_meta_desc::l3_hdr_off.width;
  u64 l3_hdr_len : eth_io::tx_meta_desc::l3_hdr_len.width;
  u64 l4_hdr_len_words : eth_io::tx_meta_desc::l4_hdr_len_in_words.width;
  u64 mss : mss_lo_bits + eth_io::tx_meta_desc::mss_hi.width;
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
  u32 status; // eth_io::rx_cdesc_base::status

  l3_type l3_proto() const {
    return l3_type(eth_io::rx_cdesc_base::l3_proto_idx.get(status));
  }
  l4_type l4_proto() const {
    return l4_type(eth_io::rx_cdesc_base::l4_proto_idx.get(status));
  }
  bool l3_csum_err() const {
    return status & eth_io::rx_cdesc_base::l3_csum_err.mask;
  }
  // Meaningful only if l4_csum_checked().
  bool l4_csum_err() const {
    return status & eth_io::rx_cdesc_base::l4_csum_err.mask;
  }
  bool l4_csum_checked() const {
    return status & eth_io::rx_cdesc_base::l4_csum_checked.mask;
  }
  bool ipv4_frag() const {
    return status & eth_io::rx_cdesc_base::ipv4_frag.mask;
  }
};

// A part of a send the device reads from memory.
struct tx_buf {
  u64 paddr;
  u32 len;
};

// A send split into its pushed first push_len bytes and the buffers behind.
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

inline void set_buf(eth_io::tx_desc &desc, const tx_buf &buf) {
  desc.len_ctrl |= eth_io::tx_desc::length.prep(buf.len);
  desc.buff_addr_lo = u32(buf.paddr);
  desc.buff_addr_hi_hdr_sz |= eth_io::tx_desc::addr_hi.prep(buf.paddr >> 32);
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
    eth_io::tx_meta_desc meta;
    eth_io::tx_desc desc;
  } descs{};
  static_assert(sizeof(descs) + llq_header_size == llq_entry_size);
  constexpr unsigned desc_words = sizeof(descs) / sizeof(u64);
  constexpr unsigned entry_words = llq_entry_size / sizeof(u64);
  const sge &first = wr.sgl.front();
  const u32 push_len = map.push_len;
  const u32 phase = q.tail.phase;
  const tx_meta &meta = wr.meta;

  descs.meta.len_ctrl =
      eth_io::tx_meta_desc::meta_desc.mask |
      eth_io::tx_meta_desc::ext_valid.mask |
      eth_io::tx_meta_desc::eth_meta_type.mask |
      eth_io::tx_meta_desc::meta_store.mask | eth_io::tx_meta_desc::first.mask |
      eth_io::tx_meta_desc::phase.prep(phase) |
      eth_io::tx_meta_desc::mss_hi.prep(meta.mss >> mss_lo_bits);
  descs.meta.word2 =
      eth_io::tx_meta_desc::l3_hdr_len.prep(meta.l3_hdr_len) |
      eth_io::tx_meta_desc::l3_hdr_off.prep(meta.l3_hdr_off) |
      eth_io::tx_meta_desc::l4_hdr_len_in_words.prep(meta.l4_hdr_len_words) |
      eth_io::tx_meta_desc::mss_lo.prep(meta.mss);

  descs.desc.len_ctrl =
      eth_io::tx_desc::req_id_hi.prep(wr.id >> req_id_lo_bits) |
      eth_io::tx_desc::phase.prep(phase) | eth_io::tx_desc::comp_req.mask;
  descs.desc.meta_ctrl = eth_io::tx_desc::req_id_lo.prep(wr.id) |
                         eth_io::tx_desc::l3_proto_idx.prep(meta.l3_proto) |
                         eth_io::tx_desc::l4_proto_idx.prep(meta.l4_proto) |
                         eth_io::tx_desc::l3_csum_en.prep(meta.l3_csum) |
                         eth_io::tx_desc::l4_csum_en.prep(meta.l4_csum) |
                         eth_io::tx_desc::tso_en.prep(meta.tso) |
                         eth_io::tx_desc::df.prep(meta.df);
  descs.desc.buff_addr_hi_hdr_sz =
      eth_io::tx_desc::header_length.prep(push_len);
  if (map.nr_bufs)
    set_buf(descs.desc, map.bufs[0]);
  if (map.nr_bufs <= 1)
    descs.desc.len_ctrl |= eth_io::tx_desc::last.mask;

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

  // On Arm the previous entry's stores must reach the device ahead of this
  // entry's, on x64 this is no instruction (DPDK patch "net/ena/base: remove
  // x86 Tx LLQ write barrier", mail-archive.com/dev@dpdk.org/msg345333.html).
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
    std::array<eth_io::tx_desc, llq_descs_per_entry> line{};

    for (unsigned i = 0; i < line.size() && buf < map.nr_bufs; i++, buf++) {
      line[i].len_ctrl = eth_io::tx_desc::phase.prep(q.tail.phase);
      set_buf(line[i], map.bufs[buf]);
      if (buf == map.nr_bufs - 1)
        line[i].len_ctrl |= eth_io::tx_desc::last.mask;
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
        .ctrl = u8(eth_io::rx_desc::first.mask | eth_io::rx_desc::last.mask |
                   eth_io::rx_desc::comp_req.mask |
                   (q.tail.phase & eth_io::rx_desc::phase.mask)),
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

// Returns completions only, the caller releases the Tx queue space.
inline size_t poll_send_cq(send_cq &c, std::span<send_wc> wc) {
  send_cq cur = c;
  size_t nr = 0;

  // No state is kept per request: the caller gives the LLQ entries of each
  // completed send, llq_entries() of its request, to tx_queue::release().
  for (const eth_io::tx_cdesc *d; nr < wc.size() && (d = cur.next());
       cur.head.advance())
    wc[nr++] = {.id = d->req_id, .status = d->status};
  c.head = cur.head;
  return nr;
}

inline size_t poll_recv_cq(recv_cq &c, sq &q, std::span<recv_wc> wc) {
  constexpr u32 whole_packet =
      eth_io::rx_cdesc_base::first.mask | eth_io::rx_cdesc_base::last.mask;
  recv_cq cur = c;
  size_t nr = 0;

  for (const eth_io::rx_cdesc_base *entry;
       nr < wc.size() && (entry = cur.next()); cur.head.advance()) {
    const eth_io::rx_cdesc_base d = *entry;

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
