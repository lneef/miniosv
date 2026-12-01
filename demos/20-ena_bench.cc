// A UDP ping/pong/receive benchmark on the ENA work request interface
// (drivers/ena/ena.hh, docs/ena-port.md), one queue pair per core.
//
// The id of a work request is the index of its buffer, so a completion names
// the buffer it is about.
//
// The default role is pong: it sends every UDP datagram for `port` back to
// its sender and needs no addresses. Ping needs the peer's addresses below.

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <endian.h>
#include <memory>
#include <span>
#include <vector>

#include <osv/align.hh>
#include <osv/clock.hh>
#include <osv/debug.hh>
#include <osv/mmu-defs.hh>
#include <osv/pagealloc.hh>
#include <osv/power.hh>
#include <osv/sched.hh>
#include <osv/virt_to_phys.hh>

#include "drivers/ena/ena.hh"

namespace {

enum class opmode { ping, pong, receive };

constexpr unsigned mac_len = 6;

struct benchmark_config {
  opmode role = opmode::pong;
  u64 runtime_s = 30;
  u16 burst_size = 32;
  u16 nb_cores = 1;
  u16 port = 1234;
  // Ping only: the peer, and the size of the IP packets to send.
  u8 dst_mac[mac_len] = {};
  u8 src_ip[4] = {10, 0, 0, 1};
  u8 dst_ip[4] = {10, 0, 0, 2};
  u16 ip_len = 128;
};

constexpr benchmark_config config{};

constexpr u8 ttl = 64;
constexpr u8 version_ihl = 0x45;
constexpr u8 proto_udp = 17;
constexpr u16 ether_type_ipv4 = 0x0800;
constexpr u16 ipv4_dont_fragment = 0x4000;
constexpr u32 ring_depth = 1024;
constexpr u64 ns_per_sec = 1'000'000'000;

struct [[gnu::packed]] ether_hdr {
  u8 dst[mac_len];
  u8 src[mac_len];
  u16 type;
};

struct [[gnu::packed]] ipv4_hdr {
  u8 version_ihl;
  u8 tos;
  u16 total_length;
  u16 packet_id;
  u16 fragment_offset;
  u8 ttl;
  u8 proto;
  u16 checksum;
  u32 src;
  u32 dst;
};

struct [[gnu::packed]] udp_hdr {
  u16 src_port;
  u16 dst_port;
  u16 len;
  u16 checksum;
};

struct [[gnu::packed]] frame {
  ether_hdr eth;
  ipv4_hdr ip;
  udp_hdr udp;
  u64 sent_ns;
};

constexpr ena::tx_meta udp_offload_base{
    .l3_csum = 1,
    .l4_csum = 1,
    .l3_proto = ENA_ETH_IO_L3_PROTO_IPV4,
    .l4_proto = ENA_ETH_IO_L4_PROTO_UDP,
    .l3_hdr_off = sizeof(ether_hdr),
    .l3_hdr_len = sizeof(ipv4_hdr),
};

// The descriptor has to repeat the DF bit of the header.
ena::tx_meta udp_offload(const frame &f) {
  ena::tx_meta meta = udp_offload_base;
  meta.df = (f.ip.fragment_offset & htobe16(ipv4_dont_fragment)) != 0;
  return meta;
}

u64 uptime_ns() { return osv::clock::uptime::now().time_since_epoch().count(); }

// What the device expects in the L4 checksum field when it does not sum the
// pseudo header itself: the folded, not complemented, sum over it.
u16 pseudo_header_sum(const ipv4_hdr &ip, u16 l4_len_be) {
  u32 sum = (ip.src & 0xffff) + (ip.src >> 16) + (ip.dst & 0xffff) +
            (ip.dst >> 16) + htobe16(ip.proto) + l4_len_be;
  sum = (sum & 0xffff) + (sum >> 16);
  sum = (sum & 0xffff) + (sum >> 16);
  return u16(sum);
}

// The checksums are left to the device.
void offload_checksums(bool l4_partial, frame &f) {
  f.ip.checksum = 0;
  f.udp.checksum = l4_partial ? pseudo_header_sum(f.ip, f.udp.len) : 0;
}

// Physically contiguous buffers, addressed by index.
struct buffer_pool {
  u8 *base = nullptr;
  u64 phys_base = 0;
  size_t bytes = 0;
  u32 buf_size = 0;

  buffer_pool() = default;
  buffer_pool(const buffer_pool &) = delete;
  buffer_pool &operator=(const buffer_pool &) = delete;
  ~buffer_pool() {
    if (base)
      memory::free_huge_page(base, bytes);
  }

  bool alloc(u32 count, u32 size) {
    buf_size = size;
    bytes = std::bit_ceil(
        std::max<size_t>(size_t(count) * size, mmu::huge_page_size));
    base = static_cast<u8 *>(memory::alloc_huge_page(bytes));
    if (base)
      phys_base = mmu::virt_to_phys(base);
    return base;
  }
  u8 *virt(u16 id) const { return base + size_t(id) * buf_size; }
  u64 phys(u16 id) const { return phys_base + u64(id) * buf_size; }
};

struct thread_block {
  ena::tx_queue txq;
  ena::cq tx_cq;
  ena::rx_queue rxq;
  ena::cq rx_cq;
  buffer_pool rx_pool; // posted to the Rx queue; pong sends them back out
  buffer_pool tx_pool; // the packets ping builds
  u64 ns = 0, pkts = 0, faulty = 0;

  ena::recv_wr rx_wr(u16 id) const {
    return {.id = id, .len = u16(rx_pool.buf_size), .paddr = rx_pool.phys(id)};
  }

  // Cannot be full: there are fewer buffers than queue entries.
  void post_rx(std::span<const ena::recv_wr> wrs) {
    [[maybe_unused]] size_t posted = ena::post_recv(rxq, wrs);
    assert(posted == wrs.size());
  }
};

struct port_info {
  ena_adapter *adapter = nullptr;
  u16 depth = 0;
  std::vector<std::unique_ptr<thread_block>> thread_blocks;
};

// One of our datagrams whose checksums the device did not find bad.
bool verify_packet(const ena::recv_wc &wc, const u8 *pkt) {
  const u32 l3 = wc.status & ENA_ETH_IO_RX_CDESC_BASE_L3_PROTO_IDX_MASK;
  const u32 l4 =
      ENA_FIELD_GET(wc.status, ENA_ETH_IO_RX_CDESC_BASE_L4_PROTO_IDX_MASK,
                    ENA_ETH_IO_RX_CDESC_BASE_L4_PROTO_IDX_SHIFT);
  const auto *f = reinterpret_cast<const frame *>(pkt);

  if (wc.len < sizeof(frame))
    return false;
  if (f->eth.type != htobe16(ether_type_ipv4) ||
      f->ip.version_ihl != version_ihl || f->ip.proto != proto_udp ||
      f->udp.dst_port != htobe16(config.port))
    return false;
  if (l3 == ENA_ETH_IO_L3_PROTO_IPV4 &&
      (wc.status & ENA_ETH_IO_RX_CDESC_BASE_L3_CSUM_ERR_MASK))
    return false;
  if ((l4 == ENA_ETH_IO_L4_PROTO_TCP || l4 == ENA_ETH_IO_L4_PROTO_UDP) &&
      !(wc.status & ENA_ETH_IO_RX_CDESC_BASE_IPV4_FRAG_MASK) &&
      (wc.status & ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK) &&
      (wc.status & ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_ERR_MASK))
    return false;
  return true;
}

// Returns the frame length.
u16 create_packet(const ena_adapter &adapter, u8 *pkt, u64 now_ns) {
  auto *f = reinterpret_cast<frame *>(pkt);

  memcpy(f->eth.src, adapter.mac_addr, mac_len);
  memcpy(f->eth.dst, config.dst_mac, mac_len);
  f->eth.type = htobe16(ether_type_ipv4);

  f->ip = {
      .version_ihl = version_ihl,
      .total_length = htobe16(config.ip_len),
      .ttl = ttl,
      .proto = proto_udp,
  };
  memcpy(&f->ip.src, config.src_ip, sizeof(f->ip.src));
  memcpy(&f->ip.dst, config.dst_ip, sizeof(f->ip.dst));

  f->udp.src_port = htobe16(config.port);
  f->udp.dst_port = htobe16(config.port);
  f->udp.len = htobe16(config.ip_len - sizeof(ipv4_hdr));

  f->sent_ns = now_ns;
  offload_checksums(adapter.l4_partial, *f);
  return sizeof(ether_hdr) + config.ip_len;
}

void print_stats(port_info &info) {
  ena_admin_basic_stats stats{};
  auto merge = [](u32 high, u32 low) { return (u64(high) << 32) | low; };

  if (ena_com_get_dev_basic_stats(&info.adapter->ena_dev, &stats))
    return;
  // Rx drops for lack of buffers land in either counter, depending on the
  // device's acceleration support.
  printf("device: rx %lu pkts %lu bytes, tx %lu pkts %lu bytes, "
         "rx drops %lu, tx drops %lu, link %s\n",
         merge(stats.rx_pkts_high, stats.rx_pkts_low),
         merge(stats.rx_bytes_high, stats.rx_bytes_low),
         merge(stats.tx_pkts_high, stats.tx_pkts_low),
         merge(stats.tx_bytes_high, stats.tx_bytes_low),
         merge(stats.rx_drops_high, stats.rx_drops_low) +
             merge(stats.rx_overruns_high, stats.rx_overruns_low),
         merge(stats.tx_drops_high, stats.tx_drops_low),
         info.adapter->link_status ? "up" : "down");
}

bool configure_port(port_info &info) {
  info.adapter = ena::device(0);
  if (!info.adapter) {
    printf("no ENA device\n");
    return false;
  }
  ena_adapter *adapter = info.adapter;
  ena_com_dev *dev = &adapter->ena_dev;

  // One depth for both directions: every buffer then fits in either queue.
  info.depth = std::min(
      {ring_depth, adapter->max_rx_ring_size, adapter->max_tx_ring_size});
  // The MTU is the device's maximum, so a receive buffer holds such a frame.
  const u32 buf_size =
      align_up<u32>(adapter->max_mtu + sizeof(ether_hdr), ENA_CACHE_LINE_SIZE);

  if (config.nb_cores > adapter->max_num_io_queues ||
      config.nb_cores > sched::cpus.size()) {
    printf("too many queues\n");
    return false;
  }

  if (ena::aenq_init(adapter)) {
    printf("aenq init failed\n");
    return false;
  }

  for (u16 i = 0; i < config.nb_cores; ++i) {
    auto &tb = *info.thread_blocks.emplace_back(new thread_block);
    if (!tb.rx_pool.alloc(info.depth, buf_size) ||
        !tb.tx_pool.alloc(config.burst_size, buf_size)) {
      printf("pool create failed\n");
      return false;
    }
    if (ena::create_rx_queue(dev, i, info.depth, tb.rxq, tb.rx_cq)) {
      printf("rx queue setup failed\n");
      return false;
    }
    if (ena::create_tx_queue(dev, i, info.depth, tb.txq, tb.tx_cq)) {
      printf("tx queue setup failed\n");
      return false;
    }
  }

  if (ena::rss_init(dev, config.nb_cores)) {
    printf("rss init failed\n");
    return false;
  }

  std::vector<ena::recv_wr> rwr;
  for (auto &tb : info.thread_blocks) {
    rwr.clear();
    for (u16 id = 0; id < info.depth - 1; ++id)
      rwr.push_back(tb->rx_wr(id));
    tb->post_rx(rwr);
  }

  printf("%u queue pair(s) of depth %u, %u byte buffers, tx burst limit %u\n",
         config.nb_cores, info.depth, buf_size,
         info.thread_blocks[0]->txq.max_burst);
  return true;
}

void close_port(port_info &info) {
  ena_com_dev *dev = &info.adapter->ena_dev;
  for (u16 i = 0; i < info.thread_blocks.size(); ++i) {
    ena_com_destroy_io_queue(dev, ENA_IO_TXQ_IDX(i));
    ena_com_destroy_io_queue(dev, ENA_IO_RXQ_IDX(i));
  }
}

// Hands the buffers of completed sends back to their owner.
template <typename F>
void reap_sends(thread_block &tb, std::span<ena::send_wc> wc, F &&done) {
  size_t nr = ena::poll_send_cq(tb.tx_cq, tb.txq, wc);
  for (size_t i = 0; i < nr; ++i)
    done(wc[i].id);
}

void lcore_ping(port_info &info, thread_block &tb) {
  std::vector<u16> free_tx(config.burst_size);
  std::vector<ena::send_wr> swr;
  std::vector<ena::recv_wr> rwr;
  std::vector<ena::send_wc> swc(config.burst_size);
  std::vector<ena::recv_wc> rwc(config.burst_size);

  for (u16 id = 0; id < config.burst_size; ++id)
    free_tx[id] = id;

  auto now = uptime_ns();
  const auto end = now + config.runtime_s * ns_per_sec;
  for (; now < end; now = uptime_ns()) {
    size_t total = 0;
    swr.clear();
    for (u16 id : free_tx) {
      u8 *pkt = tb.tx_pool.virt(id);
      u16 len = create_packet(*info.adapter, pkt, now);
      swr.push_back(
          {.id = id,
           .data = {pkt, len},
           .paddr = tb.tx_pool.phys(id),
           .meta = udp_offload(*reinterpret_cast<const frame *>(pkt))});
    }
    // The ids of the requests that did not fit stay free.
    size_t nb_tx = ena::post_send(tb.txq, swr);
    free_tx.erase(free_tx.begin(), free_tx.begin() + nb_tx);
    do {
      size_t nb_rx = ena::poll_recv_cq(tb.rx_cq, tb.rxq, rwc);
      auto received = uptime_ns();
      rwr.clear();
      for (size_t i = 0; i < nb_rx; ++i) {
        const ena::recv_wc &wc = rwc[i];
        const u8 *pkt = tb.rx_pool.virt(wc.id) + wc.offset;
        if (verify_packet(wc, pkt)) {
          tb.ns += received - reinterpret_cast<const frame *>(pkt)->sent_ns;
          ++tb.pkts;
          ++total;
        } else {
          tb.faulty++;
        }
        rwr.push_back(tb.rx_wr(wc.id));
      }
      tb.post_rx(rwr);
      reap_sends(tb, swc, [&](u16 id) { free_tx.push_back(id); });
    } while (total < nb_tx && uptime_ns() < end);
  }
}

void lcore_pong(port_info &info, thread_block &tb) {
  std::vector<ena::send_wr> swr;
  std::vector<ena::recv_wr> rwr;
  std::vector<ena::send_wc> swc(config.burst_size);
  std::vector<ena::recv_wc> rwc(config.burst_size);
  const auto end = uptime_ns() + config.runtime_s * ns_per_sec;

  while (uptime_ns() < end) {
    swr.clear();
    rwr.clear();
    size_t nb_rx = ena::poll_recv_cq(tb.rx_cq, tb.rxq, rwc);
    for (size_t i = 0; i < nb_rx; ++i) {
      const ena::recv_wc &wc = rwc[i];
      u8 *pkt = tb.rx_pool.virt(wc.id) + wc.offset;
      if (!verify_packet(wc, pkt)) {
        tb.faulty++;
        rwr.push_back(tb.rx_wr(wc.id));
        continue;
      }
      auto *f = reinterpret_cast<frame *>(pkt);
      memcpy(f->eth.dst, f->eth.src, mac_len);
      memcpy(f->eth.src, info.adapter->mac_addr, mac_len);
      std::swap(f->ip.src, f->ip.dst);
      std::swap(f->udp.src_port, f->udp.dst_port);
      f->ip.ttl = ttl;
      offload_checksums(info.adapter->l4_partial, *f);
      swr.push_back({.id = wc.id,
                     .data = {pkt, wc.len},
                     .paddr = tb.rx_pool.phys(wc.id) + wc.offset,
                     .meta = udp_offload(*f)});
    }
    // Cannot be full: the queues are as deep as there are buffers.
    [[maybe_unused]] size_t sent = ena::post_send(tb.txq, swr);
    assert(sent == swr.size());
    tb.pkts += swr.size();
    reap_sends(tb, swc, [&](u16 id) { rwr.push_back(tb.rx_wr(id)); });
    tb.post_rx(rwr);
  }
}

void lcore_recv(port_info &, thread_block &tb) {
  std::vector<ena::recv_wr> rwr;
  std::vector<ena::recv_wc> rwc(config.burst_size);
  const auto begin = uptime_ns();
  const auto end = begin + config.runtime_s * ns_per_sec;

  while (uptime_ns() < end) {
    size_t nb_rx = ena::poll_recv_cq(tb.rx_cq, tb.rxq, rwc);
    if (!nb_rx)
      continue;
    tb.pkts += nb_rx;
    rwr.clear();
    for (size_t i = 0; i < nb_rx; ++i)
      rwr.push_back(tb.rx_wr(rwc[i].id));
    tb.post_rx(rwr);
  }
  tb.ns = uptime_ns() - begin;
}

} // namespace

extern "C" void osv_app_main() {
  port_info info;

  // The kernel log has the driver's messages.
  enable_verbose();

  if (!configure_port(info))
    osv::poweroff();

  void (*lcore_fn)(port_info &, thread_block &) = nullptr;
  switch (config.role) {
  case opmode::ping:
    lcore_fn = lcore_ping;
    break;
  case opmode::pong:
    lcore_fn = lcore_pong;
    break;
  case opmode::receive:
    lcore_fn = lcore_recv;
    break;
  }

  print_stats(info);

  std::vector<std::unique_ptr<sched::thread>> threads;
  for (u16 i = 0; i < config.nb_cores; ++i) {
    threads.emplace_back(sched::thread::make(
        [&info, &tb = *info.thread_blocks[i], lcore_fn] { lcore_fn(info, tb); },
        sched::thread::attr().pin(sched::cpus[i]).name("ena-bench")));
    threads.back()->start();
  }
  for (auto &t : threads)
    t->join();

  u64 total_ns = 0, total_pkts = 0, max_ns = 0, faulty = 0;
  for (auto &tb : info.thread_blocks) {
    total_ns += tb->ns;
    total_pkts += tb->pkts;
    faulty += tb->faulty;
    max_ns = std::max(max_ns, tb->ns);
  }

  printf("Packets:%lu\n", total_pkts);
  printf("Faulty:%lu\n", faulty);
  if (config.role == opmode::ping && total_pkts) {
    printf("Latency:%.3f us\n", double(total_ns) / 1e3 / double(total_pkts));
    printf("PPS:%.0f\n", double(total_pkts) / double(config.runtime_s));
  } else if (config.role == opmode::receive && max_ns) {
    printf("PPS:%.0f\n", double(total_pkts) * ns_per_sec / double(max_ns));
  }

  print_stats(info);

  close_port(info);
  printf("done\n");
  osv::poweroff();
}
