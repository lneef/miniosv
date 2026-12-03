/*
 * ENA work request path against a simulated device.
 *
 * The data path in drivers/ena/ena_wr.hh only touches the queue memory and the
 * doorbells it is handed, so plain memory can stand in for the device: the
 * test plays the device's side of the rings and decodes what the driver wrote
 * with the descriptor definitions of the base driver.
 *
 * The controller in drivers/ena/ena_controller.hh takes the registers BAR as
 * a template parameter. The test hands it one that plays the device: it
 * answers read requests and runs the reset handshake.
 */
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include <osv/clock.hh>
#include <osv/mmu.hh>

#include "drivers/ena/ena.hh"

static int g_checks;
static int g_fails;

#define CHECK(cond)                                                            \
  do {                                                                         \
    g_checks++;                                                                \
    if (!(cond)) {                                                             \
      g_fails++;                                                               \
      printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
    }                                                                          \
  } while (0)

static void section(const char *s) { printf("  - %s\n", s); }

namespace {

constexpr u16 depth = 8;

struct llq_entry {
  ena_eth_io_tx_meta_desc meta;
  ena_eth_io_tx_desc desc;
  u8 hdr[ena::llq_header_size];
};
static_assert(sizeof(llq_entry) == ena::llq_entry_size);

// An entry that continues a send holds tx descs only.
using desc_line = std::array<ena_eth_io_tx_desc, ena::llq_descs_per_entry>;
static_assert(sizeof(desc_line) == ena::llq_entry_size);

// The device's half of one queue pair.
template <class Cdesc> struct device_cq {
  alignas(64) std::array<Cdesc, depth> ring{};
  u16 tail = 0;
  u8 phase = 1;

  Cdesc &produce() {
    Cdesc &d = ring[tail & (depth - 1)];
    if ((++tail & (depth - 1)) == 0) {
      phase ^= 1;
    }
    return d;
  }
  ena::cq<Cdesc> driver_side() const {
    return {.ring = ring.data(), .head = {.depth = depth}};
  }
};

struct tx_device {
  alignas(64) std::array<llq_entry, depth> llq{};
  u32 doorbell = 0;
  device_cq<ena_eth_io_tx_cdesc> cq;

  ena::tx_queue driver_side(u16 max_burst = 0) {
    return {{.db = &doorbell, .tail = {.depth = depth}},
            reinterpret_cast<u8 *>(llq.data()),
            max_burst};
  }
  const desc_line &line(u16 slot) const {
    return *reinterpret_cast<const desc_line *>(&llq[slot & (depth - 1)]);
  }
  void complete(u16 id, u8 status = 0) {
    const u8 phase = cq.phase;
    cq.produce() = {.req_id = id, .status = status, .flags = phase};
  }
};

struct rx_device {
  alignas(64) std::array<ena_eth_io_rx_desc, depth> ring{};
  u32 doorbell = 0;
  device_cq<ena_eth_io_rx_cdesc_base> cq;

  ena::rx_queue driver_side() {
    return {{.db = &doorbell, .tail = {.depth = depth}}, ring.data()};
  }
  void complete(u16 id, u16 len, u8 offset, u32 flags) {
    const u32 phase = cq.phase;
    cq.produce() = {
        .status = flags | (phase << ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT),
        .length = len,
        .req_id = id,
        .offset = offset,
    };
  }
};

constexpr u32 rx_whole_packet =
    ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK | ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK;

std::vector<u8> packet(size_t len) {
  std::vector<u8> data(len);
  for (size_t i = 0; i < len; i++) {
    data[i] = u8(i * 13 + 5);
  }
  return data;
}

ena::send_wr single(u16 id, std::span<const u8> data, u64 paddr,
                    ena::tx_meta meta = {}) {
  return {.id = id,
          .sgl = {{{.paddr = paddr, .buf = data.data(), .len = data.size()}}},
          .sgl_len = 1,
          .meta = meta};
}

u16 req_id(const llq_entry &e) {
  const u32 lo =
      ENA_FIELD_GET(e.desc.meta_ctrl, ENA_ETH_IO_TX_DESC_REQ_ID_LO_MASK,
                    ENA_ETH_IO_TX_DESC_REQ_ID_LO_SHIFT);
  const u32 hi =
      ENA_FIELD_GET(e.desc.len_ctrl, ENA_ETH_IO_TX_DESC_REQ_ID_HI_MASK,
                    ENA_ETH_IO_TX_DESC_REQ_ID_HI_SHIFT);
  return u16(lo | (hi << ena::req_id_lo_bits));
}

// One send of `len` bytes into an otherwise empty queue.
void check_send_layout(size_t len) {
  constexpr u16 id = 0xabcd;
  constexpr u64 paddr = 0x0000'7654'3210'f000;
  tx_device dev;
  ena::tx_queue q = dev.driver_side();
  const auto data = packet(len);
  const ena::send_wr wr = single(id, data, paddr);

  // Stale bytes of an earlier use of the slot must not survive.
  memset(&dev.llq[0], 0xff, sizeof(dev.llq[0]));

  CHECK(ena::post_send(q, {&wr, 1}) == 1);
  CHECK(dev.doorbell == 1);

  const llq_entry &e = dev.llq[0];
  const size_t push = std::min<size_t>(len, ena::llq_header_size);

  constexpr u32 meta_set = ENA_ETH_IO_TX_META_DESC_META_DESC_MASK |
                           ENA_ETH_IO_TX_META_DESC_EXT_VALID_MASK |
                           ENA_ETH_IO_TX_META_DESC_ETH_META_TYPE_MASK |
                           ENA_ETH_IO_TX_META_DESC_META_STORE_MASK |
                           ENA_ETH_IO_TX_META_DESC_FIRST_MASK |
                           ENA_ETH_IO_TX_META_DESC_PHASE_MASK;
  CHECK(e.meta.len_ctrl == meta_set);
  CHECK(e.meta.word1 == 0);
  CHECK(e.meta.word2 == 0);
  CHECK(e.meta.reserved == 0);

  constexpr u32 desc_flags = ENA_ETH_IO_TX_DESC_PHASE_MASK |
                             ENA_ETH_IO_TX_DESC_LAST_MASK |
                             ENA_ETH_IO_TX_DESC_COMP_REQ_MASK;
  constexpr u32 desc_fields =
      ENA_ETH_IO_TX_DESC_LENGTH_MASK | ENA_ETH_IO_TX_DESC_REQ_ID_HI_MASK;
  CHECK((e.desc.len_ctrl & ~desc_fields) == desc_flags);
  CHECK((e.desc.len_ctrl & ENA_ETH_IO_TX_DESC_LENGTH_MASK) == len - push);
  CHECK(req_id(e) == id);
  CHECK((e.desc.meta_ctrl & ~ENA_ETH_IO_TX_DESC_REQ_ID_LO_MASK) == 0);
  CHECK(ENA_FIELD_GET(e.desc.buff_addr_hi_hdr_sz,
                      ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK,
                      ENA_ETH_IO_TX_DESC_HEADER_LENGTH_SHIFT) == push);

  const u64 addr =
      e.desc.buff_addr_lo |
      (u64(e.desc.buff_addr_hi_hdr_sz & ENA_ETH_IO_TX_DESC_ADDR_HI_MASK) << 32);
  CHECK(addr == (len > push ? paddr + push : 0));

  CHECK(memcmp(e.hdr, data.data(), push) == 0);
  bool padded = true;
  for (size_t i = push; i < sizeof(e.hdr); i++) {
    padded &= e.hdr[i] == 0;
  }
  CHECK(padded);
}

void test_send_layout() {
  section("LLQ entry: [meta desc][tx desc][pushed header]");
  for (size_t len : {1, 7, 8, 9, 60, 64, 223, 224, 225, 232, 1514, 9015}) {
    check_send_layout(len);
  }
}

void test_send_meta() {
  section("tx_meta reaches its descriptor fields");
  tx_device dev;
  ena::tx_queue q = dev.driver_side();
  const auto data = packet(100);
  const ena::send_wr wr = single(3, data, 0x1000,
                                 {.l3_csum = 1,
                                  .l4_csum = 1,
                                  .tso = 1,
                                  .df = 1,
                                  .l3_proto = ena::l3_type::ipv4,
                                  .l4_proto = ena::l4_type::tcp,
                                  .l3_hdr_off = 14,
                                  .l3_hdr_len = 20,
                                  .l4_hdr_len_words = 5,
                                  .mss = 0x2e9b});

  CHECK(ena::post_send(q, {&wr, 1}) == 1);
  const llq_entry &e = dev.llq[0];
  const u32 ctrl = e.desc.meta_ctrl;

  CHECK((ctrl & ENA_ETH_IO_TX_DESC_L3_PROTO_IDX_MASK) ==
        ENA_ETH_IO_L3_PROTO_IPV4);
  CHECK(ENA_FIELD_GET(ctrl, ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_MASK,
                      ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_SHIFT) ==
        ENA_ETH_IO_L4_PROTO_TCP);
  CHECK(ctrl & ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK);
  CHECK(ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK);
  CHECK(ctrl & ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
  CHECK(ctrl & ENA_ETH_IO_TX_DESC_DF_MASK);
  CHECK(!(ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_PARTIAL_MASK));
  CHECK(req_id(e) == 3);

  const u32 word2 = e.meta.word2;
  CHECK((word2 & ENA_ETH_IO_TX_META_DESC_L3_HDR_LEN_MASK) == 20);
  CHECK(ENA_FIELD_GET(word2, ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_MASK,
                      ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_SHIFT) == 14);
  CHECK(ENA_FIELD_GET(word2, ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_MASK,
                      ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_SHIFT) == 5);
  const u32 mss_lo = ENA_FIELD_GET(word2, ENA_ETH_IO_TX_META_DESC_MSS_LO_MASK,
                                   ENA_ETH_IO_TX_META_DESC_MSS_LO_SHIFT);
  const u32 mss_hi =
      ENA_FIELD_GET(e.meta.len_ctrl, ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK,
                    ENA_ETH_IO_TX_META_DESC_MSS_HI_SHIFT);
  CHECK((mss_lo | (mss_hi << ena::mss_lo_bits)) == 0x2e9b);
}

void test_send_ring() {
  section("post_send stops at a full queue, release() frees it");
  tx_device dev;
  ena::tx_queue q = dev.driver_side();
  ena::send_cq c = dev.cq.driver_side();
  const auto data = packet(300);
  std::vector<ena::send_wr> wrs;
  std::array<ena::send_wc, depth> wc;
  u16 next_id = 0;
  u16 done_id = 0;

  for (u16 i = 0; i < 2 * depth; i++) {
    wrs.push_back(single(0, data, 0x2000));
  }

  CHECK(ena::poll_send_cq(c, wc) == 0);

  // Several times around the ring, so both phases are used on both sides.
  for (int round = 0; round < 5; round++) {
    const u16 free = depth - 1 - u16(next_id - done_id);
    for (auto &wr : wrs) {
      wr.id = next_id + u16(&wr - wrs.data());
    }
    CHECK(ena::post_send(q, wrs) == free);
    next_id += free;
    CHECK(q.full());
    CHECK(dev.doorbell == next_id);

    // The entries carry the phase of their lap.
    bool phases = true;
    for (u16 id = next_id - free; id != next_id; id++) {
      const llq_entry &e = dev.llq[id & (depth - 1)];
      const u32 lap_phase = ((id / depth) & 1) ^ 1;
      phases &= req_id(e) == id;
      phases &= ENA_FIELD_GET(e.desc.len_ctrl, ENA_ETH_IO_TX_DESC_PHASE_MASK,
                              ENA_ETH_IO_TX_DESC_PHASE_SHIFT) == lap_phase;
      phases &=
          ENA_FIELD_GET(e.meta.len_ctrl, ENA_ETH_IO_TX_META_DESC_PHASE_MASK,
                        ENA_ETH_IO_TX_META_DESC_PHASE_SHIFT) == lap_phase;
    }
    CHECK(phases);

    // The device completes a part of what is in flight.
    const u16 completed = 3 + round % 3;
    for (u16 i = 0; i < completed; i++) {
      dev.complete(done_id + i, u8(i));
    }
    // A short wc array takes only what fits.
    CHECK(ena::poll_send_cq(c, std::span(wc).first(2)) == 2);
    CHECK(wc[0].id == done_id && wc[0].status == 0);
    CHECK(wc[1].id == u16(done_id + 1) && wc[1].status == 1);
    CHECK(ena::poll_send_cq(c, wc) == size_t(completed - 2));
    CHECK(wc[0].id == u16(done_id + 2) && wc[0].status == 2);
    CHECK(ena::poll_send_cq(c, wc) == 0);
    done_id += completed;
    // Polling alone does not give the entries back.
    CHECK(q.full());
    q.release(completed);
    CHECK(q.free() == completed);
  }
}

void test_send_burst() {
  // Plain memory cannot show the doorbell writes inside one call, so this
  // only checks that a burst limit does not cut the batch short.
  section("post_send with a burst limit posts the whole batch");
  tx_device dev;
  ena::tx_queue q = dev.driver_side(3);
  const auto data = packet(64);
  std::vector<ena::send_wr> wrs(5, single(1, data, 0x3000));

  // The last doorbell covers the whole batch, whatever the limit is.
  CHECK(ena::post_send(q, wrs) == 5);
  CHECK(dev.doorbell == 5);
  CHECK(q.max_burst == 3);
}

// The device's reading of one send that starts at ring index `idx`.
struct sent {
  bool framed = true; // flags, phases and padding are what the device expects
  u16 id = 0;
  u16 entries = 1;
  std::vector<u8> pushed;
  std::vector<ena::tx_buf> bufs;
};

u32 lap_phase(u16 idx) { return ((idx / depth) & 1) ^ 1; }

ena::tx_buf buf_of(const ena_eth_io_tx_desc &d) {
  return {.paddr = d.buff_addr_lo |
                   (u64(d.buff_addr_hi_hdr_sz & ENA_ETH_IO_TX_DESC_ADDR_HI_MASK)
                    << 32),
          .len = d.len_ctrl & ENA_ETH_IO_TX_DESC_LENGTH_MASK};
}

sent device_read(const tx_device &dev, u16 idx) {
  constexpr u32 meta_flags = ENA_ETH_IO_TX_META_DESC_META_DESC_MASK |
                             ENA_ETH_IO_TX_META_DESC_EXT_VALID_MASK |
                             ENA_ETH_IO_TX_META_DESC_ETH_META_TYPE_MASK |
                             ENA_ETH_IO_TX_META_DESC_META_STORE_MASK |
                             ENA_ETH_IO_TX_META_DESC_FIRST_MASK;
  constexpr u32 desc_fields = ENA_ETH_IO_TX_DESC_LENGTH_MASK |
                              ENA_ETH_IO_TX_DESC_REQ_ID_HI_MASK |
                              ENA_ETH_IO_TX_DESC_LAST_MASK;
  const llq_entry &e = dev.llq[idx & (depth - 1)];
  u32 phase = lap_phase(idx);
  sent s;

  s.framed &= e.meta.len_ctrl ==
              (meta_flags | (phase << ENA_ETH_IO_TX_META_DESC_PHASE_SHIFT));
  s.framed &= (e.desc.len_ctrl & ~desc_fields) ==
              (ENA_ETH_IO_TX_DESC_COMP_REQ_MASK |
               (phase << ENA_ETH_IO_TX_DESC_PHASE_SHIFT));
  s.id = req_id(e);
  // No offload was asked for, and the bits between address and header length
  // are reserved.
  s.framed &= (e.desc.meta_ctrl & ~ENA_ETH_IO_TX_DESC_REQ_ID_LO_MASK) == 0;
  s.framed &= (e.desc.buff_addr_hi_hdr_sz &
               ~(ENA_ETH_IO_TX_DESC_ADDR_HI_MASK |
                 ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK)) == 0;

  const size_t push = ENA_FIELD_GET(e.desc.buff_addr_hi_hdr_sz,
                                    ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK,
                                    ENA_ETH_IO_TX_DESC_HEADER_LENGTH_SHIFT);
  s.framed &= push <= sizeof(e.hdr);
  s.pushed.assign(e.hdr, e.hdr + std::min(push, sizeof(e.hdr)));
  for (size_t i = push; i < sizeof(e.hdr); i++) {
    s.framed &= e.hdr[i] == 0;
  }

  bool last = e.desc.len_ctrl & ENA_ETH_IO_TX_DESC_LAST_MASK;
  if (buf_of(e.desc).len) {
    s.bufs.push_back(buf_of(e.desc));
  } else {
    // Only a send that is pushed as a whole has no buffer.
    s.framed &= last && buf_of(e.desc).paddr == 0;
  }

  while (!last && s.entries < depth) {
    const desc_line &line = dev.line(idx + s.entries);
    phase = lap_phase(idx + s.entries);
    s.entries++;
    for (const ena_eth_io_tx_desc &d : line) {
      if (last) {
        s.framed &= !d.len_ctrl && !d.meta_ctrl && !d.buff_addr_lo &&
                    !d.buff_addr_hi_hdr_sz;
        continue;
      }
      last = d.len_ctrl & ENA_ETH_IO_TX_DESC_LAST_MASK;
      s.framed &= (d.len_ctrl & ~(ENA_ETH_IO_TX_DESC_LENGTH_MASK |
                                  ENA_ETH_IO_TX_DESC_LAST_MASK)) ==
                  (phase << ENA_ETH_IO_TX_DESC_PHASE_SHIFT);
      s.framed &= d.meta_ctrl == 0 && buf_of(d).len != 0;
      s.framed &=
          (d.buff_addr_hi_hdr_sz & ~ENA_ETH_IO_TX_DESC_ADDR_HI_MASK) == 0;
      s.bufs.push_back(buf_of(d));
    }
  }
  s.framed &= last;
  return s;
}

// A send whose segments have the lengths `lens`, posted at ring index `start`.
// The device must find the bytes of the segments, in order.
void check_sgl(std::initializer_list<size_t> lens, size_t nr_bufs, u16 entries,
               u16 start) {
  constexpr u16 id = 0x8a51;
  constexpr u64 paddr_base = 0x0000'7654'0000'0000;
  constexpr u64 paddr_step = 0x0000'0001'0001'0000;
  tx_device dev;
  ena::tx_queue q = dev.driver_side();
  ena::send_cq c = dev.cq.driver_side();
  std::vector<std::vector<u8>> segs;
  std::vector<u8> whole;
  ena::send_wr wr{.id = id, .sgl = {}, .sgl_len = u16(lens.size())};

  for (size_t len : lens) {
    const size_t i = segs.size();
    auto &seg = segs.emplace_back(len);
    for (size_t b = 0; b < len; b++) {
      seg[b] = u8(whole.size() * 7 + i * 31 + 3);
      whole.push_back(seg[b]);
    }
    wr.sgl[i] = {
        .paddr = paddr_base + i * paddr_step, .buf = seg.data(), .len = len};
  }

  q.tail.idx = q.next_to_comp = start;
  q.tail.phase = u8(lap_phase(start));
  dev.doorbell = start;
  // Stale bytes of an earlier use of the slots must not survive.
  memset(static_cast<void *>(dev.llq.data()), 0xff, sizeof(dev.llq));

  CHECK(ena::llq_entries(wr) == entries);
  CHECK(ena::post_send(q, {&wr, 1}) == 1);
  CHECK(dev.doorbell == u16(start + entries));
  CHECK(q.free() == depth - 1 - entries);

  const sent s = device_read(dev, start);
  CHECK(s.framed);
  CHECK(s.id == id);
  CHECK(s.entries == entries);
  CHECK(s.bufs.size() == nr_bufs);
  CHECK(s.pushed.size() ==
        std::min<size_t>(whole.size(), ena::llq_header_size));

  // The entries of the send are the only ones written.
  bool untouched = true;
  for (u16 i = entries; i < depth; i++) {
    const auto *slot =
        reinterpret_cast<const u8 *>(&dev.llq[(start + i) & (depth - 1)]);
    untouched &= std::all_of(slot, slot + ena::llq_entry_size,
                             [](u8 b) { return b == 0xff; });
  }
  CHECK(untouched);

  // Follow the buffers back into the segments.
  std::vector<u8> seen = s.pushed;
  bool mapped = true;
  for (const ena::tx_buf &b : s.bufs) {
    const size_t i = (b.paddr - paddr_base) / paddr_step;
    const u64 off = (b.paddr - paddr_base) % paddr_step;
    if (i >= segs.size() || off + b.len > segs[i].size()) {
      mapped = false;
      break;
    }
    seen.insert(seen.end(), segs[i].begin() + off,
                segs[i].begin() + off + b.len);
  }
  CHECK(mapped);
  CHECK(seen == whole);

  // The send has one completion, whatever its number of entries.
  std::array<ena::send_wc, 2> wc;
  dev.complete(id);
  CHECK(ena::poll_send_cq(c, wc) == 1);
  CHECK(wc[0].id == id);
  CHECK(ena::poll_send_cq(c, wc) == 0);
  CHECK(q.free() == depth - 1 - entries);
  q.release(entries);
  CHECK(q.free() == depth - 1);
}

void test_send_sgl() {
  section("a send of several segments: header gathered, one tx desc per rest");
  // Every ring index of two laps, so that a send also continues across the
  // end of the ring, into the other phase.
  for (u16 start = 0; start < 2 * depth; start++) {
    check_sgl({100}, 0, 1, start);
    check_sgl({300}, 1, 1, start);
    // The header spans segments.
    check_sgl({14, 20, 100}, 0, 1, start);
    check_sgl({1, 1, 1, 1}, 0, 1, start);
    check_sgl({42, 1000}, 1, 1, start);
    check_sgl({64, 64, 64, 64}, 1, 1, start);
    // The header ends where a segment ends.
    check_sgl({224, 100}, 1, 1, start);
    check_sgl({100, 124, 50}, 1, 1, start);
    check_sgl({100, 124}, 0, 1, start);
    // More than one buffer behind the header needs a second entry.
    check_sgl({300, 500}, 2, 2, start);
    check_sgl({10, 300, 500}, 2, 2, start);
    check_sgl({224, 100, 100}, 2, 2, start);
    check_sgl({300, 0, 500}, 2, 2, start);
    check_sgl({300, 400, 500, 600}, 4, 2, start);
    check_sgl({9000, 9000, 9000, 9000}, 4, 2, start);
  }
}

void test_send_sgl_ring() {
  section("sends of two entries: taken whole or not at all");
  tx_device dev;
  ena::tx_queue q = dev.driver_side(3);
  ena::send_cq c = dev.cq.driver_side();
  const auto data = packet(600);
  const std::span<const u8> half{data.data(), 300};
  std::array<ena::send_wc, depth> wc;
  ena::send_wr two{.id = 0,
                   .sgl = {{{.paddr = 0x5000, .buf = half.data(), .len = 300},
                            {.paddr = 0x9000, .buf = half.data(), .len = 300}}},
                   .sgl_len = 2};
  std::vector<ena::send_wr> wrs;

  for (u16 id = 0; id < 4; id++) {
    two.id = id;
    wrs.push_back(two);
  }
  // Seven entries are usable: three sends fit, the fourth does not.
  CHECK(ena::post_send(q, wrs) == 3);
  CHECK(dev.doorbell == 6);
  CHECK(q.free() == 1);
  CHECK(!q.full());

  // The send in front decides: a smaller one behind it does not overtake.
  const ena::send_wr mixed[] = {wrs[3], single(4, half, 0x5000)};
  CHECK(ena::post_send(q, mixed) == 0);
  CHECK(ena::post_send(q, {&mixed[1], 1}) == 1);
  CHECK(q.full());
  CHECK(dev.doorbell == 7);

  // Completions in another order than the sends. The caller gives back what
  // the completed sends took.
  dev.complete(4);
  dev.complete(1);
  CHECK(ena::poll_send_cq(c, wc) == 2);
  CHECK(wc[0].id == 4 && wc[1].id == 1);
  CHECK(q.full());
  q.release(ena::llq_entries(mixed[1]) + ena::llq_entries(wrs[1]));
  CHECK(q.free() == 3);
  CHECK(ena::post_send(q, mixed) == 2);
  CHECK(q.full());
  CHECK(dev.doorbell == 10);

  // The second entry of id 3 is the first of the next lap.
  const sent s = device_read(dev, 7);
  CHECK(s.framed && s.id == 3 && s.entries == 2 && s.bufs.size() == 2);

  for (u16 id : {0, 2, 3, 4}) {
    dev.complete(id);
  }
  CHECK(ena::poll_send_cq(c, wc) == 4);
  q.release(depth - 1);
  CHECK(q.free() == depth - 1);
}

void test_send_sgl_laps() {
  section("mixed sends over many laps, the caller releases the entries");
  // Close to the wrap of the 16-bit ring index.
  constexpr u16 start = 0xffc0;
  tx_device dev;
  ena::tx_queue q = dev.driver_side();
  ena::send_cq c = dev.cq.driver_side();
  const auto data = packet(300);
  const ena::send_wr one = single(0, data, 0x5000);
  ena::send_wr two = one;
  std::array<ena::send_wc, 2> wc;
  std::vector<u16> in_flight; // entries of the sends in the queue, oldest first
  u16 used = 0;
  bool posts = true;
  bool space = true;
  bool polls = true;

  two.sgl[1] = one.sgl[0];
  two.sgl_len = 2;
  q.tail.idx = q.next_to_comp = start;
  q.tail.phase = u8(lap_phase(start));

  for (unsigned round = 0; round < 200; round++) {
    // Sends of one and of two entries until the next one does not fit.
    for (;;) {
      const u16 entries = (round + in_flight.size()) % 3 ? 1 : 2;
      ena::send_wr wr = entries == 2 ? two : one;
      // The ids repeat among the sends in flight.
      wr.id = u16(round & 1);
      const bool fits = depth - 1 - used >= entries;

      posts &= ena::post_send(q, {&wr, 1}) == fits;
      if (!fits) {
        break;
      }
      in_flight.push_back(entries);
      used += entries;
    }
    space &= q.free() == depth - 1 - used;
    posts &= dev.doorbell == q.tail.idx;

    // The device completes a part of them; the polls take two at a time.
    const size_t done = 1 + round % in_flight.size();
    for (size_t i = 0; i < done; i++) {
      dev.complete(u16(i));
    }
    size_t polled = 0;
    while (const size_t nr = ena::poll_send_cq(c, wc)) {
      for (size_t i = 0; i < nr; i++) {
        q.release(in_flight.front());
        used -= in_flight.front();
        in_flight.erase(in_flight.begin());
      }
      polled += nr;
      space &= q.free() == depth - 1 - used;
    }
    polls &= polled == done;
  }
  CHECK(posts);
  CHECK(space);
  CHECK(polls);
  CHECK(q.tail.idx < start);
}

void test_recv() {
  section("post_recv writes Rx descriptors, poll_recv_cq returns packets");
  rx_device dev;
  ena::rx_queue q = dev.driver_side();
  ena::recv_cq c = dev.cq.driver_side();
  std::vector<ena::recv_wr> wrs;
  std::array<ena::recv_wc, depth> wc;

  for (u16 id = 0; id < depth; id++) {
    wrs.push_back({.id = u16(0x4000 + id),
                   .len = 9216,
                   .paddr = 0x0000'1234'0000'0000 + id * 0x4000ull});
  }

  // One entry of the ring stays unused.
  CHECK(ena::post_recv(q, wrs) == depth - 1);
  CHECK(dev.doorbell == depth - 1);
  CHECK(ena::post_recv(q, wrs) == 0);

  bool descs = true;
  for (u16 i = 0; i < depth - 1; i++) {
    const ena_eth_io_rx_desc &d = dev.ring[i];
    constexpr u8 ctrl =
        ENA_ETH_IO_RX_DESC_FIRST_MASK | ENA_ETH_IO_RX_DESC_LAST_MASK |
        ENA_ETH_IO_RX_DESC_COMP_REQ_MASK | ENA_ETH_IO_RX_DESC_PHASE_MASK;
    descs &= d.length == 9216 && d.ctrl == ctrl && d.req_id == wrs[i].id;
    descs &= d.buff_addr_lo == u32(wrs[i].paddr);
    descs &= d.buff_addr_hi == u16(wrs[i].paddr >> 32);
    descs &= d.reserved2 == 0 && d.reserved6 == 0 && d.reserved16_w3 == 0;
  }
  CHECK(descs);

  CHECK(ena::poll_recv_cq(c, q, wc) == 0);

  const u32 flags =
      rx_whole_packet | ENA_ETH_IO_L3_PROTO_IPV4 |
      (ENA_ETH_IO_L4_PROTO_UDP << ENA_ETH_IO_RX_CDESC_BASE_L4_PROTO_IDX_SHIFT);
  dev.complete(0x4002, 1514, 0, flags);
  dev.complete(0x4000, 60, 2, flags);
  CHECK(ena::poll_recv_cq(c, q, wc) == 2);
  CHECK(wc[0].id == 0x4002 && wc[0].len == 1514 && wc[0].offset == 0);
  CHECK(wc[1].id == 0x4000 && wc[1].len == 60 && wc[1].offset == 2);
  CHECK((wc[0].status & ~ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK) == flags);

  // Two buffers came back, so two can be posted: the tail wraps here and
  // the second descriptor carries the other phase.
  CHECK(ena::post_recv(q, wrs) == 2);
  CHECK(dev.doorbell == depth + 1);
  CHECK((dev.ring[depth - 1].ctrl & ENA_ETH_IO_RX_DESC_PHASE_MASK) == 1);
  CHECK((dev.ring[0].ctrl & ENA_ETH_IO_RX_DESC_PHASE_MASK) == 0);

  // Completions across the wrap of the completion ring.
  for (u16 i = 0; i < depth - 1; i++) {
    dev.complete(u16(0x4100 + i), 100 + i, 0, rx_whole_packet);
  }
  CHECK(ena::poll_recv_cq(c, q, wc) == depth - 1);
  bool ids = true;
  for (u16 i = 0; i < depth - 1; i++) {
    ids &= wc[i].id == u16(0x4100 + i) && wc[i].len == 100 + i;
  }
  CHECK(ids);
  CHECK(ena::poll_recv_cq(c, q, wc) == 0);
}

// What the handler finds in the unmask register when it runs.
struct irq_probe {
  u32 unmask_reg = 0;
  u32 seen_by_handler = ~u32(0);
  unsigned calls = 0;
};

void test_qp_irq() {
  section("a queue pair interrupt runs its handler, then unmasks");
  irq_probe probe;
  ena::qp_irq irq{[](void *ctx) {
                    auto *p = static_cast<irq_probe *>(ctx);
                    p->seen_by_handler = p->unmask_reg;
                    ++p->calls;
                  },
                  &probe, &probe.unmask_reg};

  // The unmask carries no delays and marks them as not updated.
  constexpr u32 unmask = ENA_ETH_IO_INTR_REG_INTR_UNMASK_MASK |
                         ENA_ETH_IO_INTR_REG_NO_MODERATION_UPDATE_MASK;

  for (unsigned call = 1; call <= 2; call++) {
    probe.unmask_reg = 0;
    irq();
    CHECK(probe.calls == call);
    CHECK(probe.seen_by_handler == 0);
    CHECK(probe.unmask_reg == unmask);
  }
}

// The registers BAR of a simulated device.
struct test_bar {
  enum class fault {
    none,
    no_answer,          // read requests stay unanswered
    wrong_offset,       // the answer names another register
    stale_id,           // the answer carries the id of the request before
    reset_never_starts, // RESET_IN_PROGRESS is never set
    reset_never_ends,   // RESET_IN_PROGRESS is never cleared
  };
  struct reg_write {
    u32 offset;
    u32 value;
    bool operator==(const reg_write &) const = default;
  };

  static constexpr size_t size = 0x80;

  std::array<u32, size / sizeof(u32)> regs{};
  std::vector<reg_write> writes;
  fault mode = fault::none;
  unsigned direct_reads = 0;
  unsigned read_requests = 0;
  // Requests that found something else in the answer buffer than the id the
  // driver marks it with.
  unsigned unmarked_requests = 0;
  u32 last_request = 0;

  u32 &at(u64 offset) { return regs.at(offset / sizeof(u32)); }

  u32 readl(u64 offset) {
    ++direct_reads;
    return at(offset);
  }

  void writel(u64 offset, u32 value) {
    writes.push_back({u32(offset), value});

    switch (offset) {
    case ENA_REGS_MMIO_REG_READ_OFF:
      ++read_requests;
      last_request = value;
      answer(value);
      break;
    case ENA_REGS_DEV_CTL_OFF:
      if (value & ENA_REGS_DEV_CTL_DEV_RESET_MASK) {
        // A reset makes the device forget the buffer for its answers.
        at(ENA_REGS_MMIO_RESP_LO_OFF) = 0;
        at(ENA_REGS_MMIO_RESP_HI_OFF) = 0;
        if (mode != fault::reset_never_starts) {
          at(ENA_REGS_DEV_STS_OFF) |= ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK;
        }
      } else if (mode != fault::reset_never_ends) {
        at(ENA_REGS_DEV_STS_OFF) &= ~ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK;
      }
      break;
    default:
      at(offset) = value;
    }
  }

  mmioaddr_t get_mmio() { return regs.data(); }

  // What the driver wrote, without its read requests.
  std::vector<reg_write> control_writes() const {
    std::vector<reg_write> out;
    for (const reg_write &w : writes) {
      if (w.offset != ENA_REGS_MMIO_REG_READ_OFF) {
        out.push_back(w);
      }
    }
    return out;
  }

private:
  void answer(u32 request) {
    const u64 addr = u64(at(ENA_REGS_MMIO_RESP_HI_OFF)) << 32 |
                     at(ENA_REGS_MMIO_RESP_LO_OFF);
    if (!addr) {
      return;
    }

    auto *resp = mmu::phys_cast<ena_admin_ena_mmio_req_read_less_resp>(addr);
    const u16 id = request & ENA_REGS_MMIO_REG_READ_REQ_ID_MASK;
    const u16 offset = request >> ENA_REGS_MMIO_REG_READ_REG_OFF_SHIFT;

    // The driver has to mark the buffer before the device has the request.
    if (resp->req_id != u16(id + 0xDEAD)) {
      ++unmarked_requests;
    }
    if (mode == fault::no_answer) {
      return;
    }

    resp->reg_val = at(offset);
    resp->reg_off = mode == fault::wrong_offset ? offset + 4 : offset;
    // The id tells the driver that the answer is complete.
    resp->req_id = mode == fault::stale_id ? id - 1 : id;
  }
};
static_assert(ena::register_bar<test_bar>);

using test_controller = ena::basic_controller<test_bar>;
using fault = test_bar::fault;
using reg_write = test_bar::reg_write;

constexpr u32 caps_value(u32 reset_timeout, u32 dma_width, u32 admin_timeout) {
  return ENA_FIELD_PREP(reset_timeout, ENA_REGS_CAPS_RESET_TIMEOUT_MASK,
                        ENA_REGS_CAPS_RESET_TIMEOUT_SHIFT) |
         ENA_FIELD_PREP(dma_width, ENA_REGS_CAPS_DMA_ADDR_WIDTH_MASK,
                        ENA_REGS_CAPS_DMA_ADDR_WIDTH_SHIFT) |
         ENA_FIELD_PREP(admin_timeout, ENA_REGS_CAPS_ADMIN_CMD_TO_MASK,
                        ENA_REGS_CAPS_ADMIN_CMD_TO_SHIFT);
}

// A ready device behind a controller. The reset timeout of 2 is 200 ms.
struct ctrl_fixture {
  test_bar bar;
  test_controller ctrl;
  bool readless;
  bool ready;
  u32 resp_lo = 0;
  u32 resp_hi = 0;

  explicit ctrl_fixture(bool readless) : readless(readless) {
    bar.at(ENA_REGS_DEV_STS_OFF) = ENA_REGS_DEV_STS_READY_MASK;
    bar.at(ENA_REGS_CAPS_OFF) = caps_value(2, 48, 6);

    ready = ctrl.init(bar, readless) == 0;
    CHECK(ready);
    // The buffer for the answers is handed over in both read modes.
    CHECK(bar.writes.size() == 2);
    if (bar.writes.size() == 2) {
      CHECK(bar.writes[0].offset == ENA_REGS_MMIO_RESP_LO_OFF);
      CHECK(bar.writes[1].offset == ENA_REGS_MMIO_RESP_HI_OFF);
      resp_lo = bar.writes[0].value;
      resp_hi = bar.writes[1].value;
    }
    CHECK(resp_lo || resp_hi);
    bar.writes.clear();
  }

  ~ctrl_fixture() {
    // A readless device is only read by requests, each with a marked buffer.
    CHECK(!readless || bar.direct_reads == 0);
    CHECK(bar.unmarked_requests == 0);
    if (!ready) {
      return;
    }
    bar.writes.clear();
    ctrl.destroy();
    CHECK((bar.writes == std::vector<reg_write>{
                             {ENA_REGS_MMIO_RESP_LO_OFF, 0},
                             {ENA_REGS_MMIO_RESP_HI_OFF, 0},
                         }));
  }
};

template <class F> std::chrono::milliseconds elapsed_ms(F &&f) {
  const auto start = osv::clock::uptime::now();
  f();
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      osv::clock::uptime::now() - start);
}

// A wait that has to last `expect` did, and did not last much longer.
bool lasted(std::chrono::milliseconds took, std::chrono::milliseconds expect) {
  return took >= expect && took < expect + std::chrono::milliseconds(300);
}

void test_ctrl_read() {
  section("controller: a register is read directly or by a read request");
  {
    ctrl_fixture f(false);
    f.bar.at(ENA_REGS_VERSION_OFF) = 0x1234'5678;
    CHECK(f.ctrl.read(ENA_REGS_VERSION_OFF) == 0x1234'5678);
    CHECK(f.bar.direct_reads == 1);
    CHECK(f.bar.read_requests == 0);
    CHECK(f.bar.writes.empty());
  }
  {
    ctrl_fixture f(true);
    f.bar.at(ENA_REGS_VERSION_OFF) = 0x1234'5678;
    f.bar.at(ENA_REGS_AENQ_CAPS_OFF) = 0x0bad'cafe;

    CHECK(f.ctrl.read(ENA_REGS_VERSION_OFF) == 0x1234'5678);
    const u32 first = f.bar.last_request;
    CHECK(f.ctrl.read(ENA_REGS_AENQ_CAPS_OFF) == 0x0bad'cafe);
    const u32 second = f.bar.last_request;

    CHECK(f.bar.direct_reads == 0);
    CHECK(f.bar.read_requests == 2);
    // A request names the register and carries the next id.
    CHECK(first >> ENA_REGS_MMIO_REG_READ_REG_OFF_SHIFT ==
          ENA_REGS_VERSION_OFF);
    CHECK(second >> ENA_REGS_MMIO_REG_READ_REG_OFF_SHIFT ==
          ENA_REGS_AENQ_CAPS_OFF);
    CHECK((second & ENA_REGS_MMIO_REG_READ_REQ_ID_MASK) ==
          (first & ENA_REGS_MMIO_REG_READ_REQ_ID_MASK) + 1);
    CHECK(f.bar.control_writes().empty());
  }
  {
    ctrl_fixture f(true);
    CHECK(f.ctrl.reg(ENA_REGS_AQ_DB_OFF) == &f.bar.at(ENA_REGS_AQ_DB_OFF));
    f.ctrl.write(ENA_REGS_INTR_MASK_OFF, 1);
    CHECK(f.bar.at(ENA_REGS_INTR_MASK_OFF) == 1);
  }
}

void test_ctrl_read_failures() {
  section("controller: a read request without a valid answer fails "
          "(logs errors)");
  for (fault mode : {fault::no_answer, fault::stale_id}) {
    ctrl_fixture f(true);
    f.bar.at(ENA_REGS_VERSION_OFF) = 0x1234'5678;
    f.bar.mode = mode;

    u32 value = 0;
    const auto took =
        elapsed_ms([&] { value = f.ctrl.read(ENA_REGS_VERSION_OFF); });
    CHECK(value == test_controller::read_failed);
    CHECK(lasted(took, test_controller::read_timeout));

    // The failed read is not in the way of the next one.
    f.bar.mode = fault::none;
    CHECK(f.ctrl.read(ENA_REGS_VERSION_OFF) == 0x1234'5678);
  }
  {
    ctrl_fixture f(true);
    f.bar.at(ENA_REGS_VERSION_OFF) = 0x1234'5678;
    f.bar.mode = fault::wrong_offset;
    CHECK(f.ctrl.read(ENA_REGS_VERSION_OFF) == test_controller::read_failed);
  }
}

constexpr u32 reset_reason(u32 reason) {
  return ENA_REGS_DEV_CTL_DEV_RESET_MASK |
         ENA_FIELD_PREP(reason, ENA_REGS_DEV_CTL_RESET_REASON_MASK,
                        ENA_REGS_DEV_CTL_RESET_REASON_SHIFT);
}

// The registers a reset that succeeds writes, in their order.
std::vector<reg_write> reset_writes(const ctrl_fixture &f, u32 ctl) {
  return {
      {ENA_REGS_DEV_CTL_OFF, ctl},
      {ENA_REGS_MMIO_RESP_LO_OFF, f.resp_lo},
      {ENA_REGS_MMIO_RESP_HI_OFF, f.resp_hi},
      {ENA_REGS_DEV_CTL_OFF, 0},
  };
}

void test_ctrl_reset() {
  section("controller: reset writes the reason, the answer buffer, then 0");
  for (bool readless : {false, true}) {
    ctrl_fixture f(readless);

    // The device forgets the answer buffer in the reset: with read requests
    // the reset only gets through if the buffer is written again before the
    // first poll of the status.
    CHECK(f.ctrl.reset(ENA_REGS_RESET_NORMAL) == 0);
    CHECK(f.bar.control_writes() ==
          reset_writes(f, ENA_REGS_DEV_CTL_DEV_RESET_MASK));
    CHECK(f.ctrl.admin_timeout() == std::chrono::milliseconds(600));
    CHECK(!(f.bar.at(ENA_REGS_DEV_STS_OFF) &
            ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK));
  }
  {
    ctrl_fixture f(true);
    f.bar.at(ENA_REGS_CAPS_OFF) = caps_value(2, 48, 0);
    CHECK(f.ctrl.reset(ENA_REGS_RESET_SHUTDOWN) == 0);
    CHECK(f.bar.control_writes() ==
          reset_writes(f, reset_reason(ENA_REGS_RESET_SHUTDOWN)));
    // A device that names no admin timeout gets the default.
    CHECK(f.ctrl.admin_timeout() == std::chrono::seconds(3));
  }

  section("controller: a reason past the low four bits needs the capability");
  static_assert(ENA_REGS_RESET_DEVICE_REQUEST == 0x13);
  {
    ctrl_fixture f(true);
    CHECK(f.ctrl.reset(ENA_REGS_RESET_DEVICE_REQUEST) == 0);
    CHECK(f.bar.control_writes() ==
          reset_writes(f, reset_reason(ENA_REGS_RESET_GENERIC)));
  }
  {
    ctrl_fixture f(true);
    ena_admin_device_attr_feature_desc attr{};
    attr.capabilities = BIT(ENA_ADMIN_EXTENDED_RESET_REASONS);
    attr.supported_features = BIT(ENA_ADMIN_LLQ);

    CHECK(!f.ctrl.has_cap(ENA_ADMIN_EXTENDED_RESET_REASONS));
    CHECK(!f.ctrl.supports(ENA_ADMIN_LLQ));
    f.ctrl.set_attributes(attr);
    CHECK(f.ctrl.has_cap(ENA_ADMIN_EXTENDED_RESET_REASONS));
    CHECK(!f.ctrl.has_cap(ENA_ADMIN_ENI_STATS));
    CHECK(f.ctrl.supports(ENA_ADMIN_LLQ));

    CHECK(f.ctrl.reset(ENA_REGS_RESET_DEVICE_REQUEST) == 0);
    CHECK(f.bar.control_writes() ==
          reset_writes(
              f, reset_reason(0x3) |
                     ENA_FIELD_PREP(u32{0x1},
                                    ENA_REGS_DEV_CTL_RESET_REASON_EXT_MASK,
                                    ENA_REGS_DEV_CTL_RESET_REASON_EXT_SHIFT)));
  }
}

void test_ctrl_reset_failures() {
  section("controller: no reset of a device that is not ready or names no "
          "timeout (logs errors)");
  for (bool readless : {false, true}) {
    {
      ctrl_fixture f(readless);
      f.bar.at(ENA_REGS_DEV_STS_OFF) = 0;
      CHECK(f.ctrl.reset(ENA_REGS_RESET_NORMAL) == -EINVAL);
      CHECK(f.bar.control_writes().empty());
    }
    {
      ctrl_fixture f(readless);
      f.bar.at(ENA_REGS_CAPS_OFF) = caps_value(0, 48, 6);
      CHECK(f.ctrl.reset(ENA_REGS_RESET_NORMAL) == -EINVAL);
      CHECK(f.bar.control_writes().empty());
    }
  }
  {
    ctrl_fixture f(true);
    f.bar.mode = fault::no_answer;
    CHECK(f.ctrl.reset(ENA_REGS_RESET_NORMAL) == -ETIME);
    CHECK(f.bar.control_writes().empty());
  }

  section("controller: reset gives up after the device's reset timeout "
          "(logs errors)");
  constexpr std::chrono::milliseconds reset_timeout{200};
  for (bool readless : {false, true}) {
    {
      ctrl_fixture f(readless);
      f.bar.mode = fault::reset_never_starts;

      int rc = 0;
      const auto took =
          elapsed_ms([&] { rc = f.ctrl.reset(ENA_REGS_RESET_NORMAL); });
      CHECK(rc == -ETIME);
      CHECK(lasted(took, reset_timeout));
      // The reset is not taken back.
      auto expect = reset_writes(f, ENA_REGS_DEV_CTL_DEV_RESET_MASK);
      expect.pop_back();
      CHECK(f.bar.control_writes() == expect);
    }
    {
      ctrl_fixture f(readless);
      f.bar.mode = fault::reset_never_ends;

      int rc = 0;
      const auto took =
          elapsed_ms([&] { rc = f.ctrl.reset(ENA_REGS_RESET_NORMAL); });
      CHECK(rc == -ETIME);
      CHECK(lasted(took, reset_timeout));
      CHECK(f.bar.control_writes() ==
            reset_writes(f, ENA_REGS_DEV_CTL_DEV_RESET_MASK));
    }
  }
}

void test_ctrl_version() {
  section("controller: the controller version has to be 0.0.1 or newer "
          "(logs an error)");
  constexpr u32 impl_id = 0x5a << ENA_REGS_CONTROLLER_VERSION_IMPL_ID_SHIFT;

  for (bool readless : {false, true}) {
    ctrl_fixture f(readless);
    f.bar.at(ENA_REGS_VERSION_OFF) = 0x0001'0002;

    // The implementation id is no part of the version.
    f.bar.at(ENA_REGS_CONTROLLER_VERSION_OFF) = impl_id;
    CHECK(f.ctrl.check_version() == -EOPNOTSUPP);
    f.bar.at(ENA_REGS_CONTROLLER_VERSION_OFF) = impl_id | 1;
    CHECK(f.ctrl.check_version() == 0);
    f.bar.at(ENA_REGS_CONTROLLER_VERSION_OFF) =
        1 << ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_SHIFT;
    CHECK(f.ctrl.check_version() == 0);
    CHECK(f.bar.control_writes().empty());
  }
}

void test_ctrl_dma_width() {
  section("controller: DMA address widths of 32 to 48 bits (logs errors)");
  ctrl_fixture f(true);

  for (u32 width : {31u, 49u}) {
    f.bar.at(ENA_REGS_CAPS_OFF) = caps_value(2, width, 6);
    CHECK(f.ctrl.read_dma_width() == -EINVAL);
    CHECK(f.ctrl.dma_addr_bits() == 0);
  }
  for (u32 width : {32u, 48u}) {
    f.bar.at(ENA_REGS_CAPS_OFF) = caps_value(2, width, 6);
    CHECK(f.ctrl.read_dma_width() == 0);
    CHECK(f.ctrl.dma_addr_bits() == width);
  }
  CHECK(f.bar.control_writes().empty());
}

} // namespace

int os_ena_main() {
  printf("ENA work request path and controller test (simulated device)\n");
  printf("============================================================\n");

  test_send_layout();
  test_send_meta();
  test_send_ring();
  test_send_burst();
  test_send_sgl();
  test_send_sgl_ring();
  test_send_sgl_laps();
  test_recv();
  test_qp_irq();
  test_ctrl_read();
  test_ctrl_read_failures();
  test_ctrl_reset();
  test_ctrl_reset_failures();
  test_ctrl_version();
  test_ctrl_dma_width();

  printf("\nran %d checks, %d failure(s)\n", g_checks, g_fails);
  if (g_fails == 0) {
    printf("RESULT: ALL ENA TESTS PASSED\n");
    return 0;
  }
  printf("RESULT: %d ENA TEST(S) FAILED\n", g_fails);
  return 1;
}
