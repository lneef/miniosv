/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The ENA driver: the probe and the one-time bring-up of the work request
// path in ena_wr.hh. docs/ena-port.md describes the model.

#include <atomic>
#include <memory>
#include <span>

#include <osv/msi.hh>
#include <osv/sched.hh>

#include "drivers/driver.hh"
#include "drivers/pci-device.hh"

#include "base/ena_com.h"
#include "ena_admin.hh"
#include "ena_aenq.hh"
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
  // The base driver relies on its state starting out zeroed.
  ena_com_dev ena_dev{};

  pci::device *pci_dev;

  ena::admin_queue admin;
  ena::aenq aenq;

  // What the device was told about the host. It stays allocated while the
  // device is in use.
  ena::dma_buf host_info;

  // The admin interrupt (MSI-X entry 0) stays masked: the events are polled
  // (ena::poll_aenq()). The manager hands out the vectors of the queue pairs.
  std::unique_ptr<interrupt_manager> intr;

  // The LLQ in the memory BAR. nullptr if the device does not take the entry
  // layout post_send() writes; no queue pair can be created then.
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

// Handles the events the device has posted since the last call. Nothing else
// does: adapter->link_status only changes here. One caller at a time.
void poll_aenq(ena_adapter *adapter);

// Runs in interrupt context when the device has new completions for the pair,
// so it must not block. It may use the pair's queues if nothing else does at
// the same time. A call without new completions is possible.
using irq_handler = void (*)(void *ctx);

struct qp_attr {
  // Entries, powers of two within the adapter's ring size limits.
  u16 tx_depth;
  u16 rx_depth;
  // Fixed for the lifetime of the pair. Without a handler the pair has no
  // interrupt and its completion queues are polled.
  irq_handler irq = nullptr;
  void *irq_ctx = nullptr;
  // The CPU the interrupt is delivered to. nullptr keeps the kernel's
  // default, on x64 the CPU with APIC ID 0.
  sched::cpu *irq_cpu = nullptr;
};

// The interrupt of a queue pair. The device masks it when it fires; it is
// unmasked again once the handler has returned.
struct qp_irq {
  irq_handler handler;
  void *ctx;
  // Both completion queues share the vector, so the unmask register of one
  // of them reaches it.
  volatile u32 *unmask_reg;

  // No moderation: the delays are 0 and are not updated.
  static constexpr u32 unmask_value =
      ENA_ETH_IO_INTR_REG_INTR_UNMASK_MASK |
      ENA_ETH_IO_INTR_REG_NO_MODERATION_UPDATE_MASK;

  void unmask() const { ena_shim_write32(unmask_value, unmask_reg); }

  void operator()() const {
    handler(ctx);
    unmask();
  }
};

// A Tx queue and an Rx queue with their completion queues, and the interrupt
// the two completion queues share. The pair holds all there is to know about
// its queues: the driver keeps no table of them.
struct qp {
  tx_queue tx;
  send_cq tx_cq;
  rx_queue rx;
  recv_cq rx_cq;
  msix_vector *irq = nullptr;
};

// Creates a queue pair. `index` selects its MSI-X entry, so no two pairs that
// exist at the same time share one. With attr.irq the interrupt is registered
// and unmasked before the call returns. Destroy with destroy_qp().
int create_qp(ena_adapter *adapter, u16 index, const qp_attr &attr, qp &q);
// Blocks until a running interrupt handler of the pair has returned.
void destroy_qp(ena_adapter *adapter, qp &q);

// Selects the hash function, key and fields, then spreads over the given Rx
// queues of created pairs, round-robin. Without it the device's defaults
// apply.
int rss_init(ena_adapter *adapter, std::span<const rx_queue *const> rx_queues);

// Read through the admin queue.
int get_basic_stats(ena_adapter *adapter, basic_stats &stats);

} // namespace ena
