/*
 * ENA work request path against a simulated device.
 *
 * The data path in drivers/ena/ena_wr.hh only touches the queue memory and the
 * doorbells it is handed, so plain memory can stand in for the device: the
 * test plays the device's side of the rings and decodes what the driver wrote
 * with the descriptor definitions of the base driver.
 */
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#include "drivers/ena/ena_wr.hh"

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
  ena::cq driver_side() const {
    return {.ring = reinterpret_cast<const u8 *>(ring.data()),
            .entry_size = sizeof(Cdesc),
            .head = {.depth = depth}};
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
  const ena::send_wr wr{.id = id, .data = data, .paddr = paddr};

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
  const ena::send_wr wr{
      .id = 3,
      .data = data,
      .paddr = 0x1000,
      .meta = {.l3_csum = 1,
               .l4_csum = 1,
               .tso = 1,
               .df = 1,
               .l3_proto = ENA_ETH_IO_L3_PROTO_IPV4,
               .l4_proto = ENA_ETH_IO_L4_PROTO_TCP,
               .l3_hdr_off = 14,
               .l3_hdr_len = 20,
               .l4_hdr_len_words = 5,
               .mss = 0x2e9b},
  };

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
  section("post_send stops at a full queue, poll_send_cq releases it");
  tx_device dev;
  ena::tx_queue q = dev.driver_side();
  ena::cq c = dev.cq.driver_side();
  const auto data = packet(300);
  std::vector<ena::send_wr> wrs;
  std::array<ena::send_wc, depth> wc;
  u16 next_id = 0;
  u16 done_id = 0;

  for (u16 i = 0; i < 2 * depth; i++) {
    wrs.push_back({.id = 0, .data = data, .paddr = 0x2000});
  }

  CHECK(ena::poll_send_cq(c, q, wc) == 0);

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
    CHECK(ena::poll_send_cq(c, q, std::span(wc).first(2)) == 2);
    CHECK(wc[0].id == done_id && wc[0].status == 0);
    CHECK(wc[1].id == u16(done_id + 1) && wc[1].status == 1);
    CHECK(ena::poll_send_cq(c, q, wc) == size_t(completed - 2));
    CHECK(wc[0].id == u16(done_id + 2) && wc[0].status == 2);
    CHECK(ena::poll_send_cq(c, q, wc) == 0);
    done_id += completed;
    CHECK(!q.full());
  }
}

void test_send_burst() {
  // Plain memory cannot show the doorbell writes inside one call, so this
  // only checks that a burst limit does not cut the batch short.
  section("post_send with a burst limit posts the whole batch");
  tx_device dev;
  ena::tx_queue q = dev.driver_side(3);
  const auto data = packet(64);
  std::vector<ena::send_wr> wrs(5, {.id = 1, .data = data, .paddr = 0x3000});

  // The last doorbell covers the whole batch, whatever the limit is.
  CHECK(ena::post_send(q, wrs) == 5);
  CHECK(dev.doorbell == 5);
  CHECK(q.max_burst == 3);
}

void test_recv() {
  section("post_recv writes Rx descriptors, poll_recv_cq returns packets");
  rx_device dev;
  ena::rx_queue q = dev.driver_side();
  ena::cq c = dev.cq.driver_side();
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

} // namespace

int os_ena_main() {
  printf("ENA work request path test (simulated device)\n");
  printf("=============================================\n");

  test_send_layout();
  test_send_meta();
  test_send_ring();
  test_send_burst();
  test_recv();

  printf("\nran %d checks, %d failure(s)\n", g_checks, g_fails);
  if (g_fails == 0) {
    printf("RESULT: ALL ENA TESTS PASSED\n");
    return 0;
  }
  printf("RESULT: %d ENA TEST(S) FAILED\n", g_fails);
  return 1;
}
