/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include <bit>
#include <cerrno>

#include <osv/debug.h>

#include "processor.hh"

#include "ena_aenq.hh"

namespace ena {

namespace {

static_assert(std::has_single_bit(aenq::depth));

constexpr u32 aenq_caps =
    ENA_FIELD_PREP(u32{aenq::depth}, ENA_REGS_AENQ_CAPS_AENQ_DEPTH_MASK,
                   ENA_ZERO_SHIFT) |
    ENA_FIELD_PREP(u32{sizeof(ena_admin_aenq_entry)},
                   ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_MASK,
                   ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_SHIFT);

} // namespace

int aenq::init(controller &dev) {
  _ring = dma_buf(depth * sizeof(ena_admin_aenq_entry));
  if (!_ring) {
    tprintf_e("ena", "Cannot allocate the event queue");
    return -ENOMEM;
  }

  _head = depth;
  _phase = 1;
  _head_db = dev.reg(ENA_REGS_AENQ_HEAD_DB_OFF);

  // This goes after the admin queue's setup and before its first command.
  dev.write(ENA_REGS_AENQ_BASE_LO_OFF, lower_32_bits(_ring.phys()));
  dev.write(ENA_REGS_AENQ_BASE_HI_OFF, upper_32_bits(_ring.phys()));
  dev.write(ENA_REGS_AENQ_CAPS_OFF, aenq_caps);

  return 0;
}

void aenq::destroy() {
  _ring.reset();
  _head_db = nullptr;
}

void aenq::enable() {
  if (_head != depth)
    tprintf_e("ena", "Event queue enabled in an invalid state, head %u", _head);

  processor::store_barrier();
  *_head_db = depth;
}

const ena_admin_aenq_entry *aenq::front() const {
  const ena_admin_aenq_entry *event =
      &_ring.as<ena_admin_aenq_entry>()[_head & (depth - 1)];
  const u8 flags =
      *static_cast<const volatile u8 *>(&event->aenq_common_desc.flags);

  if ((flags & ENA_ADMIN_AENQ_COMMON_DESC_PHASE_MASK) != _phase)
    return nullptr;

  // The device writes the phase bit last, so the rest of the event may only
  // be read after the bit was seen.
  processor::load_barrier();
  return event;
}

void aenq::pop() {
  if ((++_head & (depth - 1)) == 0)
    _phase ^= 1;
}

void aenq::release() {
  // The doorbell is written after all handled events were read.
  processor::full_barrier();
  *_head_db = _head;
}

} // namespace ena
