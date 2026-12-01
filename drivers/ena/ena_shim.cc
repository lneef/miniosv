/* SPDX-License-Identifier: BSD-3-Clause */

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <string_view>

#include <osv/clock.hh>
#include <osv/contiguous_alloc.hh>
#include <osv/debug.h>
#include <osv/sched.hh>
#include <osv/virt_to_phys.hh>

#include "processor.hh"

#include "ena_shim.h"

namespace {

constexpr const char *log_tag = "ena";

constexpr logger_severity severity(ena_shim_log_level level) {
  switch (level) {
  case ENA_SHIM_LOG_INFO:
    return logger_info;
  case ENA_SHIM_LOG_WARN:
    return logger_warn;
  case ENA_SHIM_LOG_ERR:
    break;
  }
  return logger_error;
}

} // namespace

void ena_shim_log(ena_shim_log_level level, const char *fmt, ...) {
  char msg[256];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);

  std::string_view text(msg);
  if (text.ends_with('\n'))
    msg[text.size() - 1] = '\0';
  tprintf(log_tag, severity(level), "%s", msg);
}

u64 ena_shim_uptime_us() {
  using namespace std::chrono;
  return duration_cast<microseconds>(
             osv::clock::uptime::now().time_since_epoch())
      .count();
}

void ena_shim_usleep(u64 us) {
  sched::thread::sleep(std::chrono::microseconds(us));
}

void ena_shim_udelay(u64 us) {
  const u64 end = ena_shim_uptime_us() + us;

  while (ena_shim_uptime_us() < end)
    processor::spin_hint();
}

void ena_shim_mb() { processor::mfence(); }

bool ena_shim_event_wait(ena_wait_event_t *event, u64 timeout_us) {
  sched::timer timer(*sched::thread::current());

  timer.set(std::chrono::microseconds(timeout_us));
  WITH_LOCK(event->mutex) {
    while (!event->signalled && !timer.expired())
      event->cond.wait(&event->mutex, &timer);
    return std::exchange(event->signalled, false);
  }
}

void ena_shim_event_signal(ena_wait_event_t *event) {
  WITH_LOCK(event->mutex) {
    event->signalled = true;
    event->cond.wake_all();
  }
}

void ena_shim_event_clear(ena_wait_event_t *event) {
  WITH_LOCK(event->mutex) { event->signalled = false; }
}

void *ena_shim_alloc_coherent(size_t size, size_t alignment, dma_addr_t *phys) {
  void *virt = memory::alloc_phys_contiguous_aligned(
      size, std::max<size_t>(alignment, ENA_CACHE_LINE_SIZE), false);

  if (!virt) {
    *phys = 0;
    return nullptr;
  }
  memset(virt, 0, size);
  *phys = mmu::virt_to_phys(virt);
  return virt;
}

void ena_shim_free_coherent(void *virt) {
  if (virt)
    memory::free_phys_contiguous_aligned(virt);
}
