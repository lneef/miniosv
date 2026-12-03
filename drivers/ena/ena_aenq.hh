/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The asynchronous event notification queue (AENQ): a ring in host memory
// into which the device writes events such as a link change. Nothing here
// blocks, but the queue is meant for thread context and one caller at a time.

#include <concepts>

#include "base/ena_com.h"
#include "ena_dma.hh"

namespace ena {

class aenq {
public:
  static constexpr u16 depth = 16;

  // Allocates the ring and hands it to the device. To be called after the
  // admin queue is set up and before its first command.
  int init(ena_com_dev &dev);

  // Frees the ring. The device must not write events any more.
  void destroy();

  // Offers all entries to the device. Events arrive from here on.
  void enable();

  // Hands the events the device has written since the last call to `handle`,
  // in the order they were written.
  template <std::invocable<const ena_admin_aenq_entry &> F>
  void poll(F &&handle) {
    bool any = false;

    while (const ena_admin_aenq_entry *event = front()) {
      handle(*event);
      pop();
      any = true;
    }
    if (any)
      release();
  }

private:
  // The oldest unhandled event, nullptr if there is none.
  const ena_admin_aenq_entry *front() const;
  void pop();
  // Returns the handled entries to the device.
  void release();

  dma_buf _ring;
  volatile u32 *_head_db = nullptr;
  // Counts the handled entries, not wrapped at the depth.
  u16 _head = 0;
  // What the phase bit of a new event is. It flips with every lap.
  u8 _phase = 0;
};

} // namespace ena
