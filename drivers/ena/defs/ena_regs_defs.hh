/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#pragma once

// The registers of the registers BAR.

#include "ena_common_defs.hh"

namespace ena::regs {

enum class reset_reason_types : u32 {
  normal = 0,
  keep_alive_to = 1,
  admin_to = 2,
  miss_tx_cmpl = 3,
  inv_rx_req_id = 4,
  inv_tx_req_id = 5,
  too_many_rx_descs = 6,
  init_err = 7,
  driver_invalid_state = 8,
  os_trigger = 9,
  os_netdev_wd = 10,
  shutdown = 11,
  user_trigger = 12,
  generic = 13,
  miss_interrupt = 14,
  suspected_poll_starvation = 15,
  rx_descriptor_malformed = 16,
  tx_descriptor_malformed = 17,
  missing_admin_interrupt = 18,
  device_request = 19,
  miss_first_interrupt = 20,
};

// ena_registers offsets

// 0 base
inline constexpr u16 version_off = 0x0;
inline constexpr u16 controller_version_off = 0x4;
inline constexpr u16 caps_off = 0x8;
inline constexpr u16 aq_base_lo_off = 0x10;
inline constexpr u16 aq_base_hi_off = 0x14;
inline constexpr u16 aq_caps_off = 0x18;
inline constexpr u16 acq_base_lo_off = 0x20;
inline constexpr u16 acq_base_hi_off = 0x24;
inline constexpr u16 acq_caps_off = 0x28;
inline constexpr u16 aq_db_off = 0x2c;
inline constexpr u16 aenq_caps_off = 0x34;
inline constexpr u16 aenq_base_lo_off = 0x38;
inline constexpr u16 aenq_base_hi_off = 0x3c;
inline constexpr u16 aenq_head_db_off = 0x40;
inline constexpr u16 intr_mask_off = 0x4c;
inline constexpr u16 dev_ctl_off = 0x54;
inline constexpr u16 dev_sts_off = 0x58;
inline constexpr u16 mmio_reg_read_off = 0x5c;
inline constexpr u16 mmio_resp_lo_off = 0x60;
inline constexpr u16 mmio_resp_hi_off = 0x64;

namespace version {
inline constexpr field<u32> minor_version{7, 0};
inline constexpr field<u32> major_version{15, 8};
} // namespace version

namespace controller_version {
inline constexpr field<u32> subminor_version{7, 0};
inline constexpr field<u32> minor_version{15, 8};
inline constexpr field<u32> major_version{23, 16};
inline constexpr field<u32> impl_id{31, 24};
} // namespace controller_version

namespace caps {
inline constexpr field<u32> contiguous_queue_required{0};
inline constexpr field<u32> reset_timeout{5, 1};
inline constexpr field<u32> dma_addr_width{15, 8};
inline constexpr field<u32> admin_cmd_to{19, 16};
} // namespace caps

namespace aq_caps {
inline constexpr field<u32> aq_depth{15, 0};
inline constexpr field<u32> aq_entry_size{31, 16};
} // namespace aq_caps

namespace acq_caps {
inline constexpr field<u32> acq_depth{15, 0};
inline constexpr field<u32> acq_entry_size{31, 16};
} // namespace acq_caps

namespace aenq_caps {
inline constexpr field<u32> aenq_depth{15, 0};
inline constexpr field<u32> aenq_entry_size{31, 16};
} // namespace aenq_caps

namespace dev_ctl {
inline constexpr field<u32> dev_reset{0};
inline constexpr field<u32> aq_restart{1};
inline constexpr field<u32> quiescent{2};
inline constexpr field<u32> io_resume{3};
inline constexpr field<u32> reset_reason_ext{27, 24};
inline constexpr field<u32> reset_reason{31, 28};
} // namespace dev_ctl

namespace dev_sts {
inline constexpr field<u32> ready{0};
inline constexpr field<u32> aq_restart_in_progress{1};
inline constexpr field<u32> aq_restart_finished{2};
inline constexpr field<u32> reset_in_progress{3};
inline constexpr field<u32> reset_finished{4};
inline constexpr field<u32> fatal_error{5};
inline constexpr field<u32> quiescent_state_in_progress{6};
inline constexpr field<u32> quiescent_state_achieved{7};
} // namespace dev_sts

namespace mmio_reg_read {
inline constexpr field<u32> req_id{15, 0};
inline constexpr field<u32> reg_off{31, 16};
} // namespace mmio_reg_read

} // namespace ena::regs
