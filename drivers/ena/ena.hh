/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The ENA driver: the probe and the one-time bring-up of the work request
// path in ena_wr.hh. docs/ena-port.md describes the model.

#include <atomic>
#include <memory>
#include <span>

#include <osv/mmio.hh>
#include <osv/msi.hh>
#include <osv/sched.hh>

#include "drivers/driver.hh"
#include "drivers/pci-device.hh"

#include "ena_admin.hh"
#include "ena_aenq.hh"
#include "ena_controller.hh"
#include "ena_dma.hh"
#include "ena_wr.hh"

inline constexpr u16 ena_pci_vendor_id = 0x1d0f;
inline constexpr u16 ena_pci_device_ids[] = {
    0xec20, // VF
    0xec21, // VF, reserved
};

// As the kernel numbers them: the registers are BAR 0, the LLQ is BAR 2.
enum class ena_bar : int {
  regs = 1,
  mem = 3,
};

inline constexpr u32 ena_mmio_disable_reg_read = BIT(0);
inline constexpr unsigned ena_ctrl_msix_entry = 0;

// Both completion queues of pair q signal this MSI-X entry.
constexpr unsigned ENA_IO_IRQ_IDX(u16 q) { return ena_ctrl_msix_entry + 1 + q; }

struct ena_adapter {
  ena::controller ctrl;

  pci::device *pci_dev;

  ena::admin_queue admin;
  ena::aenq aenq;

  // What the device was told about the host. Kept while the device is in use.
  ena::dma_buf host_info;

  // Hands out the vectors of the queue pairs. MSI-X entry 0 has none.
  std::unique_ptr<interrupt_manager> intr;

  // The LLQ in the memory BAR, nullptr without the layout post_send() writes.
  u8 *llq = nullptr;
  // LLQ entries the device takes between two doorbells, 0 if it has no limit.
  u16 max_tx_burst = 0;

  u32 max_tx_ring_size;
  u32 max_rx_ring_size;
  u32 max_num_io_queues;
  // Descriptors the device takes for one packet.
  u16 max_tx_sgl_size;
  u16 max_mtu;
  // The Tx L4 checksum offload needs the pseudo header sum in the packet.
  bool l4_partial;

  u8 mac_addr[6];

  std::atomic<bool> link_status;

  u32 all_aenq_groups;
};

namespace ena {

class driver : public hw::hw_driver {
public:
  explicit driver(ena_adapter *adapter) : _adapter(adapter) {}
  ~driver() override;

  std::string get_name() const override { return "ena"; }
  void dump_config() override;

  static hw::hw_driver *probe(hw::hw_device *dev);

private:
  ena_adapter *_adapter;
};

// The device's counters.
struct basic_stats {
  u64 rx_pkts;
  u64 rx_bytes;
  u64 tx_pkts;
  u64 tx_bytes;
  u64 rx_drops;
  u64 rx_overruns;
  u64 tx_drops;
};

// One-time bring-up, in this order: aenq_init(), the queues, rss_init().

// The index-th probed device, or nullptr.
ena_adapter *device(unsigned index);

// Subscribes to the link change and configuration notification events.
int aenq_init(ena_adapter *adapter);

// Handles the events the device has posted since the last call.
void poll_aenq(ena_adapter *adapter);

// A queue pair's completion interrupt handler. Runs in interrupt context.
using irq_handler = void (*)(void *ctx);

struct qp_attr {
  // Entries, powers of two within the adapter's ring size limits.
  u16 tx_depth;
  u16 rx_depth;
  // Fixed for the pair's lifetime. Without a handler the pair has no interrupt.
  irq_handler irq = nullptr;
  void *irq_ctx = nullptr;
  // The CPU the interrupt is delivered to. nullptr keeps the kernel's default.
  sched::cpu *irq_cpu = nullptr;
};

// The interrupt of a queue pair.
struct qp_irq {
  irq_handler handler;
  void *ctx;
  // The unmask register of one of the two CQs, which share the vector.
  volatile u32 *unmask_reg;

  // No moderation: the delays are 0 and are not updated.
  static constexpr u32 unmask_value =
      ENA_ETH_IO_INTR_REG_INTR_UNMASK_MASK |
      ENA_ETH_IO_INTR_REG_NO_MODERATION_UPDATE_MASK;

  void unmask() const {
    processor::store_barrier();
    mmio_setl(unmask_reg, unmask_value);
  }

  void operator()() const {
    // The handler must not block. It may use the pair's queues if nothing
    // else does at the same time, and a call without new completions is
    // possible.
    handler(ctx);
    // The device has masked the interrupt when it fired.
    unmask();
  }
};

// A Tx and an Rx queue, their completion queues and the interrupt those share.
struct qp {
  tx_queue tx;
  send_cq tx_cq;
  rx_queue rx;
  recv_cq rx_cq;
  msix_vector *irq = nullptr;
};

// Creates a queue pair. Destroy with destroy_qp().
int create_qp(ena_adapter *adapter, u16 index, const qp_attr &attr, qp &q);
// Blocks until a running interrupt handler of the pair has returned.
void destroy_qp(ena_adapter *adapter, qp &q);

// Sets up RSS over the given Rx queues, replacing the device's defaults.
int rss_init(ena_adapter *adapter, std::span<const rx_queue *const> rx_queues);

// Read through the admin queue.
int get_basic_stats(ena_adapter *adapter, basic_stats &stats);

} // namespace ena
