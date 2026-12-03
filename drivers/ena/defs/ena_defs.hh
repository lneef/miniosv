/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The device interface: the part of the DPDK driver's base/ena_defs the driver
// uses; take what a new feature needs from there. An upstream prefix is the
// namespace here (ena_admin_: ena::admin), a _MASK/_SHIFT pair one ena::field.

#include "ena_common_defs.hh"
#include "ena_regs_defs.hh"
#include "ena_admin_defs.hh"
#include "ena_eth_io_defs.hh"
