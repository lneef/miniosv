// A UDP ping/pong/receive benchmark on the ENA work request interface
// (drivers/ena/ena.hh, docs/ena-port.md), one queue pair per core.
//
// The id of a work request is the index of its buffer, so a completion names
// the buffer it is about.
//
// The default role is pong: it sends every UDP datagram for `port` back to
// its sender and needs no addresses. Ping needs the peer's addresses below.

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <endian.h>
#include <memory>
#include <new>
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
  // Pong and receive sleep until the queue pair's interrupt instead of
  // polling an empty completion queue.
  bool irq = false;
  // With irq: the time between an interrupt and the next for a completion.
  std::chrono::microseconds rx_irq_delay{0};
  std::chrono::microseconds tx_irq_delay{0};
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
    .l3_proto = ena::l3_type::ipv4,
    .l4_proto = ena::l4_type::udp,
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
  ena::qp qp;
  buffer_pool rx_pool; // posted to the Rx queue; pong sends them back out
  buffer_pool tx_pool; // the packets ping builds
  u64 ns = 0, pkts = 0, faulty = 0;
  // Interrupt mode. The handler counts, flags the interrupt and wakes the
  // thread, which is not there yet when the first interrupt can fire.
  std::atomic<sched::thread *> thread = nullptr;
  std::atomic<bool> irq_pending = false;
  u64 irqs = 0;

  static void on_irq(void *ctx) {
    auto *tb = static_cast<thread_block *>(ctx);

    ++tb->irqs;
    tb->irq_pending.store(true, std::memory_order_release);
    if (sched::thread *t = tb->thread.load(std::memory_order_acquire))
      t->wake_with_irq_disabled();
  }

  // Called after an empty poll. Returns once an interrupt has fired since
  // the previous call or the run is over. The flag is cleared before the
  // caller polls again, so no completion is slept on.
  void idle(u64 end_ns) {
    if (!config.irq)
      return;
    sched::timer timeout(*sched::thread::current());

    timeout.set(
        osv::clock::uptime::time_point(std::chrono::nanoseconds(end_ns)));
    sched::thread::wait_until([&] {
      return irq_pending.load(std::memory_order_acquire) || timeout.expired();
    });
    irq_pending.store(false, std::memory_order_release);
  }

  ena::recv_wr rx_wr(u16 id) const {
    return {.id = id, .len = u16(rx_pool.buf_size), .paddr = rx_pool.phys(id)};
  }

  // Every send is one buffer, so it takes one LLQ entry.
  static ena::send_wr tx_wr(u16 id, const u8 *pkt, u16 len, u64 paddr) {
    return {.id = id,
            .sgl = {{{.paddr = paddr, .buf = pkt, .len = len}}},
            .sgl_len = 1,
            .meta = udp_offload(*reinterpret_cast<const frame *>(pkt))};
  }

  // Cannot be full: there are fewer buffers than queue entries.
  void post_rx(std::span<const ena::recv_wr> wrs) {
    [[maybe_unused]] size_t posted = ena::post_recv(qp.rx, wrs);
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
  const ena::l4_type l4 = wc.l4_proto();
  const auto *f = reinterpret_cast<const frame *>(pkt);

  if (wc.len < sizeof(frame))
    return false;
  if (f->eth.type != htobe16(ether_type_ipv4) ||
      f->ip.version_ihl != version_ihl || f->ip.proto != proto_udp ||
      f->udp.dst_port != htobe16(config.port))
    return false;
  if (wc.l3_proto() == ena::l3_type::ipv4 && wc.l3_csum_err())
    return false;
  if ((l4 == ena::l4_type::tcp || l4 == ena::l4_type::udp) && !wc.ipv4_frag() &&
      wc.l4_csum_checked() && wc.l4_csum_err())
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
  ena::basic_stats stats{};

  if (ena::get_basic_stats(info.adapter, stats))
    return;
  ena::poll_aenq(info.adapter);
  // Rx drops for lack of buffers land in either counter, depending on the
  // device's acceleration support.
  printf("device: rx %lu pkts %lu bytes, tx %lu pkts %lu bytes, "
         "rx drops %lu, tx drops %lu, link %s\n",
         stats.rx_pkts, stats.rx_bytes, stats.tx_pkts, stats.tx_bytes,
         stats.rx_drops + stats.rx_overruns, stats.tx_drops,
         info.adapter->link_status ? "up" : "down");
}

bool configure_port(port_info &info) {
  info.adapter = ena::device(0);
  if (!info.adapter) {
    printf("no ENA device\n");
    return false;
  }
  ena_adapter *adapter = info.adapter;

  // One depth for both directions: every buffer then fits in either queue.
  info.depth = std::min(
      {ring_depth, adapter->max_rx_ring_size, adapter->max_tx_ring_size});
  // The MTU is the device's maximum, so a receive buffer holds such a frame.
  const u32 buf_size =
      align_up<u32>(adapter->max_mtu + sizeof(ether_hdr),
                    std::hardware_destructive_interference_size);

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
    ena::qp_attr attr{.tx_depth = info.depth, .rx_depth = info.depth};
    if (config.irq) {
      attr.irq = thread_block::on_irq;
      attr.irq_ctx = &tb;
      attr.irq_cpu = sched::cpus[i];
    }
    // Without irq the driver refuses a delay.
    attr.rx_irq_delay = config.rx_irq_delay;
    attr.tx_irq_delay = config.tx_irq_delay;
    if (int rc = ena::create_qp(adapter, i, attr, tb.qp)) {
      printf("queue pair setup failed: %d\n", rc);
      return false;
    }
  }

  std::vector<const ena::rx_queue *> rx_queues;
  for (const auto &tb : info.thread_blocks)
    rx_queues.push_back(&tb->qp.rx);
  if (ena::rss_init(adapter, rx_queues)) {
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
         info.thread_blocks[0]->qp.tx.max_burst);
  return true;
}

void close_port(port_info &info) {
  for (auto &tb : info.thread_blocks)
    ena::destroy_qp(info.adapter, tb->qp);
}

// Hands the buffers of completed sends back to their owner and their LLQ
// entries back to the queue.
template <typename F>
void reap_sends(thread_block &tb, std::span<ena::send_wc> wc, F &&done) {
  size_t nr = ena::poll_send_cq(tb.qp.tx_cq, wc);
  tb.qp.tx.release(nr * ena::llq_entries(1));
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
      swr.push_back(tb.tx_wr(id, pkt, len, tb.tx_pool.phys(id)));
    }
    // The ids of the requests that did not fit stay free.
    size_t nb_tx = ena::post_send(tb.qp.tx, swr);
    free_tx.erase(free_tx.begin(), free_tx.begin() + nb_tx);
    do {
      size_t nb_rx = ena::poll_recv_cq(tb.qp.rx_cq, tb.qp.rx, rwc);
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
    size_t nb_rx = ena::poll_recv_cq(tb.qp.rx_cq, tb.qp.rx, rwc);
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
      swr.push_back(
          tb.tx_wr(wc.id, pkt, wc.len, tb.rx_pool.phys(wc.id) + wc.offset));
    }
    // Cannot be full: the queues are as deep as there are buffers.
    [[maybe_unused]] size_t sent = ena::post_send(tb.qp.tx, swr);
    assert(sent == swr.size());
    tb.pkts += swr.size();
    reap_sends(tb, swc, [&](u16 id) { rwr.push_back(tb.rx_wr(id)); });
    tb.post_rx(rwr);
    if (!nb_rx)
      tb.idle(end);
  }
}

void lcore_recv(port_info &, thread_block &tb) {
  std::vector<ena::recv_wr> rwr;
  std::vector<ena::recv_wc> rwc(config.burst_size);
  const auto begin = uptime_ns();
  const auto end = begin + config.runtime_s * ns_per_sec;

  while (uptime_ns() < end) {
    size_t nb_rx = ena::poll_recv_cq(tb.qp.rx_cq, tb.qp.rx, rwc);
    if (!nb_rx) {
      tb.idle(end);
      continue;
    }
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
        [&info, &tb = *info.thread_blocks[i], lcore_fn] {
          tb.thread.store(sched::thread::current(), std::memory_order_release);
          lcore_fn(info, tb);
        },
        sched::thread::attr().pin(sched::cpus[i]).name("ena-bench")));
    threads.back()->start();
  }
  for (auto &t : threads)
    t->join();

  u64 total_ns = 0, total_pkts = 0, max_ns = 0, faulty = 0, irqs = 0;
  for (auto &tb : info.thread_blocks) {
    irqs += tb->irqs;
    total_ns += tb->ns;
    total_pkts += tb->pkts;
    faulty += tb->faulty;
    max_ns = std::max(max_ns, tb->ns);
  }

  printf("Packets:%lu\n", total_pkts);
  printf("Faulty:%lu\n", faulty);
  if (config.irq)
    printf("Interrupts:%lu\n", irqs);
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
