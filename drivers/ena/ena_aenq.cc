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
    regs::aenq_caps::aenq_depth.prep(aenq::depth) |
    regs::aenq_caps::aenq_entry_size.prep(sizeof(admin::aenq_entry));

} // namespace

int aenq::init(controller &dev) {
  _ring = dma_buf(depth * sizeof(admin::aenq_entry));
  if (!_ring) {
    tprintf_e("ena", "Cannot allocate the event queue");
    return -ENOMEM;
  }

  _head = depth;
  _phase = 1;
  _head_db = dev.reg(regs::aenq_head_db_off);

  // This goes after the admin queue's setup and before its first command.
  dev.write(regs::aenq_base_lo_off, lower_32_bits(_ring.phys()));
  dev.write(regs::aenq_base_hi_off, upper_32_bits(_ring.phys()));
  dev.write(regs::aenq_caps_off, aenq_caps);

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

const admin::aenq_entry *aenq::front() const {
  const admin::aenq_entry *event =
      &_ring.as<admin::aenq_entry>()[_head & (depth - 1)];
  const u8 flags =
      *static_cast<const volatile u8 *>(&event->aenq_common_desc.flags);

  if ((flags & admin::aenq_common_desc::phase.mask) != _phase)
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
