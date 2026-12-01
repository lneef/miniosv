/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The ENA driver: the probe and the one-time bring-up of the work request
// path in ena_wr.hh. docs/ena-port.md describes the model.

#include <atomic>
#include <memory>

#include <osv/msi.hh>
#include <osv/sched.hh>

#include "drivers/driver.hh"
#include "drivers/pci-device.hh"

#include "base/ena_com.h"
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

constexpr u16 ENA_IO_TXQ_IDX(u16 q) { return 2 * q; }
constexpr u16 ENA_IO_RXQ_IDX(u16 q) { return 2 * q + 1; }

struct ena_adapter {
  ena_com_dev ena_dev;

  pci::device *pci_dev;

  // MSI-X vector 0 wakes the control path thread, which serves the admin
  // completions and the events. The handler itself only sets ctrl_pending.
  std::unique_ptr<interrupt_manager> ctrl_intr;
  std::unique_ptr<sched::thread> ctrl_thread;
  std::atomic<bool> ctrl_pending;
  std::atomic<bool> closed;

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

  // Registers the devices the kernel's PCI enumeration did not reach. To be
  // called before the probes run.
  static void discover();
  static hw::hw_driver *probe(hw::hw_device *dev);

private:
  ena_adapter *_adapter;
};

// One-time bring-up, in this order: aenq_init(), the queues, rss_init().

// The index-th probed device, or nullptr.
ena_adapter *device(unsigned index);

// Subscribes to the link change and configuration notification events.
int aenq_init(ena_adapter *adapter);

// Queue pair `index` with `depth` entries, a power of two within the
// adapter's ring size limit. Destroy with ena_com_destroy_io_queue().
int create_tx_queue(ena_com_dev *dev, u16 index, u16 depth, tx_queue &q, cq &c);
int create_rx_queue(ena_com_dev *dev, u16 index, u16 depth, rx_queue &q, cq &c);

// Spreads over Rx queues 0 to nr_rx_queues - 1, which must exist.
int rss_init(ena_com_dev *dev, u16 nr_rx_queues);

} // namespace ena
