/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The device as its registers BAR presents it: register reads and writes, the
// reset, and what the registers and the device attributes tell about the
// device (version, DMA address width, timeouts, features).
//
// Thread context only: a register read may take a mutex and spin until the
// device has answered, the reset sleeps. write() and the registers reg()
// hands out are plain register accesses.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <mutex>

#include <osv/clock.hh>
#include <osv/debug.h>
#include <osv/mmio.hh>
#include <osv/mutex.h>

#include "drivers/pci-function.hh"
#include "processor.hh"

#include "ena_defs.hh"
#include "ena_dma.hh"

namespace ena {

// What the controller uses of the registers BAR: a pci::bar or a test's device.
template <class B>
concept register_bar = requires(B &bar, u64 offset, u32 value) {
  { bar.readl(offset) } -> std::same_as<u32>;
  bar.writel(offset, value);
  { bar.get_mmio() } -> std::convertible_to<mmioaddr_t>;
};

// How long to wait before the device is polled again after `polls` polls.
constexpr u32 backoff_delay_us(u32 polls) {
  constexpr u32 min_delay_us = 100;
  constexpr u32 max_delay_us = 5000;
  constexpr u32 max_exp = 16;

  return std::min(max_delay_us, min_delay_us << std::min(polls, max_exp));
}
static_assert(backoff_delay_us(0) == 100);
static_assert(backoff_delay_us(5) == 3200);
static_assert(backoff_delay_us(6) == 5000);
static_assert(backoff_delay_us(16) == 5000);
static_assert(backoff_delay_us(17) == 5000);
static_assert(backoff_delay_us(31) == 5000);
static_assert(backoff_delay_us(32) == 5000);
static_assert(backoff_delay_us(600) == 5000);

// Sleeps for backoff_delay_us(polls).
void poll_backoff(u32 polls);

template <register_bar Bar> class basic_controller {
public:
  // What read() returns if the device did not answer.
  static constexpr u32 read_failed = 0xFFFFFFFF;
  // How long read() waits for the answer to a read request.
  static constexpr std::chrono::milliseconds read_timeout{200};

  // Prepares the register reads. `regs` has to stay mapped until destroy().
  int init(Bar &regs, bool readless);

  // Takes the buffer back from the device and frees it.
  void destroy();

  // The register's value, read_failed if the device did not answer.
  u32 read(u16 offset);

  // Writes a register.
  void write(u16 offset, u32 value) {
    // pci::bar::writel() alone is a plain store.
    processor::store_barrier();
    _regs->writel(offset, value);
  }

  // The doorbell or interrupt unmask register at `offset`.
  volatile u32 *reg(u32 offset) const {
    // The device names such a register by its offset and it is written per
    // queue. A store through the pointer is a plain store:
    // processor::store_barrier() goes before it.
    return static_cast<volatile u32 *>(mmio_a(_regs->get_mmio(), offset));
  }

  // Resets the device and reads the admin timeout it asks for.
  int reset(ena_regs_reset_reason_types reason);

  // Logs the versions and checks that the driver supports the controller.
  int check_version();

  // Reads how many bits of an address in host memory the device takes.
  int read_dma_width();

  // What the device says about itself through the admin queue.
  void set_attributes(const ena_admin_device_attr_feature_desc &attr) {
    _supported_features = attr.supported_features;
    _capabilities = attr.capabilities;
  }

  // False for all features until set_attributes().
  bool supports(ena_admin_aq_feature_id id) const {
    return _supported_features & BIT(id);
  }
  bool has_cap(ena_admin_aq_caps_id id) const {
    return _capabilities & BIT(id);
  }

  // Valid after read_dma_width().
  u32 dma_addr_bits() const { return _dma_addr_bits; }
  // How long an admin command may take. Valid after reset().
  std::chrono::microseconds admin_timeout() const { return _admin_timeout; }

private:
  int wait_reset_state(u32 timeout, u32 state);
  void write_read_resp_addr();

  Bar *_regs = nullptr;

  bool _readless = false;
  // One read request at a time.
  mutex _read_lock;
  dma_buf _read_resp;
  u16 _read_seq = 0;

  u32 _supported_features = 0;
  u32 _capabilities = 0;
  u32 _dma_addr_bits = 0;
  std::chrono::microseconds _admin_timeout{0};
};

namespace controller_detail {

using clock = osv::clock::uptime;

// The unit of the timeouts in ENA_REGS_CAPS.
inline constexpr std::chrono::milliseconds caps_timeout_unit{100};
// For a device that names no admin timeout.
inline constexpr std::chrono::seconds default_admin_timeout{3};

inline constexpr u32 min_dma_addr_bits = 32;
inline constexpr u32 max_dma_addr_bits = 48;

// The oldest controller the driver supports: 0.0.1.
inline constexpr u32 min_ctrl_version =
    (0 << ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_SHIFT) |
    (0 << ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_SHIFT) | 1;

// Added to the id of a read request to get an id no answer carries.
inline constexpr u16 read_poison = 0xDEAD;

// A reset reason's two halves. The high one needs extended reset reasons.
inline constexpr unsigned reset_reason_low_bits = 4;
inline constexpr unsigned reset_reason_high_bits = 4;

constexpr u32 reset_ctl_value(u32 reason, bool extended_reasons) {
  const u32 low = reason & (BIT(reset_reason_low_bits) - 1);
  const u32 high =
      (reason >> reset_reason_low_bits) & (BIT(reset_reason_high_bits) - 1);
  u32 value = ENA_REGS_DEV_CTL_DEV_RESET_MASK |
              low << ENA_REGS_DEV_CTL_RESET_REASON_SHIFT;

  if (extended_reasons) {
    value |= high << ENA_REGS_DEV_CTL_RESET_REASON_EXT_SHIFT;
  } else if (high) {
    // The device would take the low half for another reason.
    value = ENA_REGS_DEV_CTL_DEV_RESET_MASK |
            ENA_FIELD_PREP(u32{ENA_REGS_RESET_GENERIC},
                           ENA_REGS_DEV_CTL_RESET_REASON_MASK,
                           ENA_REGS_DEV_CTL_RESET_REASON_SHIFT);
  }
  return value;
}
static_assert(reset_ctl_value(ENA_REGS_RESET_NORMAL, false) ==
              ENA_REGS_DEV_CTL_DEV_RESET_MASK);
static_assert(reset_ctl_value(ENA_REGS_RESET_SHUTDOWN, false) ==
              (ENA_REGS_DEV_CTL_DEV_RESET_MASK |
               ENA_FIELD_PREP(u32{ENA_REGS_RESET_SHUTDOWN},
                              ENA_REGS_DEV_CTL_RESET_REASON_MASK,
                              ENA_REGS_DEV_CTL_RESET_REASON_SHIFT)));
static_assert(reset_ctl_value(ENA_REGS_RESET_SHUTDOWN, true) ==
              reset_ctl_value(ENA_REGS_RESET_SHUTDOWN, false));
static_assert(reset_ctl_value(ENA_REGS_RESET_DEVICE_REQUEST, false) ==
              (ENA_REGS_DEV_CTL_DEV_RESET_MASK |
               ENA_FIELD_PREP(u32{ENA_REGS_RESET_GENERIC},
                              ENA_REGS_DEV_CTL_RESET_REASON_MASK,
                              ENA_REGS_DEV_CTL_RESET_REASON_SHIFT)));
static_assert(reset_ctl_value(ENA_REGS_RESET_DEVICE_REQUEST, true) ==
              (ENA_REGS_DEV_CTL_DEV_RESET_MASK |
               ENA_FIELD_PREP(u32{ENA_REGS_RESET_DEVICE_REQUEST} &
                                  (BIT(reset_reason_low_bits) - 1),
                              ENA_REGS_DEV_CTL_RESET_REASON_MASK,
                              ENA_REGS_DEV_CTL_RESET_REASON_SHIFT) |
               ENA_FIELD_PREP(u32{ENA_REGS_RESET_DEVICE_REQUEST} >>
                                  reset_reason_low_bits,
                              ENA_REGS_DEV_CTL_RESET_REASON_EXT_MASK,
                              ENA_REGS_DEV_CTL_RESET_REASON_EXT_SHIFT)));

} // namespace controller_detail

template <register_bar Bar>
int basic_controller<Bar>::init(Bar &regs, bool readless) {
  // The device gets the buffer whether it is readless or not.
  _read_resp = dma_buf(sizeof(ena_admin_ena_mmio_req_read_less_resp));
  // No register was written and _regs is not set, so destroy() must not be
  // called after this failure.
  if (!_read_resp)
    return -ENOMEM;

  _regs = &regs;
  _readless = readless;
  _read_seq = 0;
  write_read_resp_addr();
  return 0;
}

template <register_bar Bar> void basic_controller<Bar>::destroy() {
  write(ENA_REGS_MMIO_RESP_LO_OFF, 0);
  write(ENA_REGS_MMIO_RESP_HI_OFF, 0);
  _read_resp.reset();
}

template <register_bar Bar> void basic_controller<Bar>::write_read_resp_addr() {
  write(ENA_REGS_MMIO_RESP_LO_OFF, lower_32_bits(_read_resp.phys()));
  write(ENA_REGS_MMIO_RESP_HI_OFF, upper_32_bits(_read_resp.phys()));
}

template <register_bar Bar> u32 basic_controller<Bar>::read(u16 offset) {
  using controller_detail::clock;

  // The value is returned as it is, so a register that reads as all ones is
  // taken for a failure as well.
  if (!_readless)
    return _regs->readl(offset);

  // A readless device does not let its registers be read directly: it answers
  // a read request in the buffer in host memory.
  std::lock_guard guard(_read_lock);

  // The device writes the answer.
  volatile auto *resp = _read_resp.as<ena_admin_ena_mmio_req_read_less_resp>();
  const u16 seq = ++_read_seq;

  // An answer to an earlier request must not pass for this one's.
  resp->req_id = u16(seq + controller_detail::read_poison);
  // The device may answer as soon as it has the request; write() puts the
  // store of the id ahead of it.
  write(ENA_REGS_MMIO_REG_READ_OFF,
        ENA_FIELD_PREP(u32{offset}, ENA_REGS_MMIO_REG_READ_REG_OFF_MASK,
                       ENA_REGS_MMIO_REG_READ_REG_OFF_SHIFT) |
            (seq & ENA_REGS_MMIO_REG_READ_REQ_ID_MASK));

  const auto deadline = clock::now() + read_timeout;

  for (;;) {
    // Before the look at the answer: a thread that was off the CPU past the
    // deadline still finds an answer that came in time.
    const bool expired = deadline < clock::now();

    if (resp->req_id == seq)
      break;
    if (expired) {
      tprintf_e("ena",
                "Reading reg failed for timeout. expected: req id[%u] "
                "offset[%u] actual: req id[%u] offset[%u]",
                unsigned{seq}, unsigned{offset}, unsigned{resp->req_id},
                unsigned{resp->reg_off});
      return read_failed;
    }
    processor::spin_hint();
  }

  // The rest of the answer is only read once its id was seen.
  processor::load_barrier();
  if (resp->reg_off != offset) {
    tprintf_e("ena", "Read failure: wrong offset provided");
    return read_failed;
  }
  return resp->reg_val;
}

// Polls until ENA_REGS_DEV_STS_RESET_IN_PROGRESS has the given state.
template <register_bar Bar>
int basic_controller<Bar>::wait_reset_state(u32 timeout, u32 state) {
  using controller_detail::clock;

  const auto deadline =
      clock::now() + timeout * controller_detail::caps_timeout_unit;

  for (u32 polls = 0;; polls++) {
    const u32 status = read(ENA_REGS_DEV_STS_OFF);

    if (status == read_failed) {
      tprintf_e("ena", "Reg read timeout occurred");
      return -ETIME;
    }
    if ((status & ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK) == state)
      return 0;
    if (deadline < clock::now())
      return -ETIME;

    poll_backoff(polls);
  }
}

template <register_bar Bar>
int basic_controller<Bar>::reset(ena_regs_reset_reason_types reason) {
  const u32 status = read(ENA_REGS_DEV_STS_OFF);
  const u32 caps = read(ENA_REGS_CAPS_OFF);
  int rc;

  if (status == read_failed || caps == read_failed) {
    tprintf_e("ena", "Reg read32 timeout occurred");
    return -ETIME;
  }
  if (!(status & ENA_REGS_DEV_STS_READY_MASK)) {
    tprintf_e("ena", "Device isn't ready, can't reset device");
    return -EINVAL;
  }

  const u32 timeout = ENA_FIELD_GET(caps, ENA_REGS_CAPS_RESET_TIMEOUT_MASK,
                                    ENA_REGS_CAPS_RESET_TIMEOUT_SHIFT);
  if (!timeout) {
    tprintf_e("ena", "Invalid timeout value");
    return -EINVAL;
  }

  // The first write: the failures above leave the device as it was.
  write(ENA_REGS_DEV_CTL_OFF,
        controller_detail::reset_ctl_value(
            reason, has_cap(ENA_ADMIN_EXTENDED_RESET_REASONS)));
  // The reset makes the device forget its queues, and also where its answers
  // to read requests go, which the next read needs again.
  write_read_resp_addr();

  rc = wait_reset_state(timeout, ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK);
  if (rc) {
    tprintf_e("ena", "Reset indication didn't turn on");
    return rc;
  }

  write(ENA_REGS_DEV_CTL_OFF, 0);
  rc = wait_reset_state(timeout, 0);
  if (rc) {
    tprintf_e("ena", "Reset indication didn't turn off");
    return rc;
  }

  const u32 admin_timeout = ENA_FIELD_GET(caps, ENA_REGS_CAPS_ADMIN_CMD_TO_MASK,
                                          ENA_REGS_CAPS_ADMIN_CMD_TO_SHIFT);
  if (admin_timeout)
    _admin_timeout = admin_timeout * controller_detail::caps_timeout_unit;
  else
    _admin_timeout = controller_detail::default_admin_timeout;

  return 0;
}

template <register_bar Bar> int basic_controller<Bar>::check_version() {
  const u32 ver = read(ENA_REGS_VERSION_OFF);
  const u32 ctrl_ver = read(ENA_REGS_CONTROLLER_VERSION_OFF);

  if (ver == read_failed || ctrl_ver == read_failed) {
    tprintf_e("ena", "Reg read timeout occurred");
    return -ETIME;
  }

  tprintf_i(
      "ena", "ENA device version: %d.%d",
      ENA_FIELD_GET(ver, ENA_REGS_VERSION_MAJOR_VERSION_MASK,
                    ENA_REGS_VERSION_MAJOR_VERSION_SHIFT),
      ENA_FIELD_GET(ver, ENA_REGS_VERSION_MINOR_VERSION_MASK, ENA_ZERO_SHIFT));
  tprintf_i(
      "ena", "ENA controller version: %d.%d.%d implementation version %d",
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_MASK,
                    ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_SHIFT),
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_MASK,
                    ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_SHIFT),
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_SUBMINOR_VERSION_MASK,
                    ENA_ZERO_SHIFT),
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_IMPL_ID_MASK,
                    ENA_REGS_CONTROLLER_VERSION_IMPL_ID_SHIFT));

  // The implementation id does not count.
  const u32 version =
      ctrl_ver & (ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_MASK |
                  ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_MASK |
                  ENA_REGS_CONTROLLER_VERSION_SUBMINOR_VERSION_MASK);

  if (version < controller_detail::min_ctrl_version) {
    tprintf_e("ena", "ENA ctrl version is lower than the minimal ctrl "
                     "version the driver supports");
    return -EOPNOTSUPP;
  }
  return 0;
}

template <register_bar Bar> int basic_controller<Bar>::read_dma_width() {
  const u32 caps = read(ENA_REGS_CAPS_OFF);

  if (caps == read_failed) {
    tprintf_e("ena", "Reg read timeout occurred");
    return -ETIME;
  }

  const u32 width = ENA_FIELD_GET(caps, ENA_REGS_CAPS_DMA_ADDR_WIDTH_MASK,
                                  ENA_REGS_CAPS_DMA_ADDR_WIDTH_SHIFT);

  if (width < controller_detail::min_dma_addr_bits ||
      width > controller_detail::max_dma_addr_bits) {
    tprintf_e("ena", "DMA width illegal value: %d", width);
    return -EINVAL;
  }

  _dma_addr_bits = width;
  return 0;
}

// The driver's controller, compiled once in ena_controller.cc.
extern template class basic_controller<pci::bar>;

using controller = basic_controller<pci::bar>;

} // namespace ena
