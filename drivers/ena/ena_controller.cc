/* SPDX-License-Identifier: BSD-3-Clause */

#include <osv/sched.hh>

#include "ena_controller.hh"

namespace ena {

void poll_backoff(u32 polls) {
  sched::thread::sleep(std::chrono::microseconds(backoff_delay_us(polls)));
}

template class basic_controller<pci::bar>;

} // namespace ena
