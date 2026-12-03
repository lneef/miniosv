/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The device interface: the registers, admin commands and descriptors in
// base/ena_defs, which is the DPDK driver's copy of the definitions, and the
// macros those are written and used with.

#include <cstdint>

#include <osv/types.h>

#define BIT(nr) (UINT32_C(1) << (nr))
#define GENMASK(h, l) (((~UINT32_C(0)) << (l)) & (~UINT32_C(0) >> (31 - (h))))
#define GENMASK_ULL(h, l)                                                      \
  (((~UINT64_C(0)) << (l)) & (~UINT64_C(0) >> (63 - (h))))

#define ENA_FIELD_GET(value, mask, offset) (((value) & (mask)) >> (offset))
#define ENA_FIELD_PREP(value, mask, offset) (((value) << (offset)) & (mask))
#define ENA_ZERO_SHIFT 0

extern "C" {
#include "base/ena_defs/ena_includes.h"
}
