/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * The platform layer of the ENA base driver (ena_com) on MiniOSv. Whatever
 * ena_com needs and the kernel does not offer in this form is implemented here
 * and in ena_shim.cc. The header is included from C (ena_com.c) and from C++.
 *
 * Nothing of ena_com runs in interrupt context: the MSI-X handler only wakes
 * the control path thread (ena.cc). Locks and wait events may therefore block.
 */

#ifndef ENA_SHIM_H_
#define ENA_SHIM_H_

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <osv/condvar.h>
#include <osv/mutex.h>
#include <osv/types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ena_adapter;
typedef struct ena_adapter ena_netdev;
typedef u64 dma_addr_t;
typedef void *ena_mem_handle_t;

#define ENA_COM_OK 0
#define ENA_COM_NO_MEM (-ENOMEM)
#define ENA_COM_INVAL (-EINVAL)
#define ENA_COM_NO_SPACE (-ENOSPC)
#define ENA_COM_NO_DEVICE (-ENODEV)
#define ENA_COM_TIMER_EXPIRED (-ETIME)
#define ENA_COM_TRY_AGAIN (-EAGAIN)
#define ENA_COM_UNSUPPORTED (-EOPNOTSUPP)

#define ENA_ADMIN_OS_DPDK 3

#define SZ_256 (256U)
#define SZ_4K (4096U)
#define ENA_CACHE_LINE_SIZE 64
#define ENA_CDESC_RING_SIZE_ALIGNMENT (1 << 12)

#define ____cacheline_aligned __attribute__((aligned(ENA_CACHE_LINE_SIZE)))
#define __iomem

#ifndef likely
#define likely(x) __builtin_expect(!!(x), 1)
#endif
#ifndef unlikely
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

#define ENA_TOUCH(x) ((void)(x))
#define prefetchw(x) __builtin_prefetch((x), 1)

#define BIT(nr) (UINT32_C(1) << (nr))
#define BIT64(nr) (UINT64_C(1) << (nr))
#define GENMASK(h, l) (((~UINT32_C(0)) << (l)) & (~UINT32_C(0) >> (31 - (h))))
#define GENMASK_ULL(h, l)                                                      \
  (((~UINT64_C(0)) << (l)) & (~UINT64_C(0) >> (63 - (h))))

#define ENA_FIELD_GET(value, mask, offset) (((value) & (mask)) >> (offset))
#define ENA_FIELD_PREP(value, mask, offset) (((value) << (offset)) & (mask))
#define ENA_ZERO_SHIFT 0

#define ENA_MIN32(x, y) ((u32)(x) < (u32)(y) ? (u32)(x) : (u32)(y))
#define ENA_MAX32(x, y) ((u32)(x) > (u32)(y) ? (u32)(x) : (u32)(y))

#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))

#define MAX_ERRNO 4095
#define IS_ERR(x) ((unsigned long)(x) >= (unsigned long)-MAX_ERRNO)
#define ERR_PTR(error) ((void *)(long)(error))
#define PTR_ERR(ptr) ((long)(ptr))

/* Logging. The messages of ena_com end in a newline, the kernel's logger adds
 * its own, so ena_shim_log() drops the trailing one.
 */
enum ena_shim_log_level {
  ENA_SHIM_LOG_INFO,
  ENA_SHIM_LOG_WARN,
  ENA_SHIM_LOG_ERR,
};

void ena_shim_log(enum ena_shim_log_level level, const char *fmt, ...);

#define ena_trc_dbg(dev, format, ...) ENA_TOUCH(dev)
#define ena_trc_info(dev, format, ...)                                         \
  (ENA_TOUCH(dev), ena_shim_log(ENA_SHIM_LOG_INFO, format, ##__VA_ARGS__))
#define ena_trc_warn(dev, format, ...)                                         \
  (ENA_TOUCH(dev), ena_shim_log(ENA_SHIM_LOG_WARN, format, ##__VA_ARGS__))
#define ena_trc_err(dev, format, ...)                                          \
  (ENA_TOUCH(dev), ena_shim_log(ENA_SHIM_LOG_ERR, format, ##__VA_ARGS__))

#define ENA_WARN(cond, dev, format, ...)                                       \
  do {                                                                         \
    if (unlikely(cond))                                                        \
      ena_trc_err(dev, "Warn failed on %s:%d:" format, __func__,               \
                  __LINE__, ##__VA_ARGS__);                                    \
  } while (0)

/* Time, in microseconds of uptime. */
typedef u64 ena_time_t;

u64 ena_shim_uptime_us(void);
/* Blocks the calling thread. */
void ena_shim_usleep(u64 us);
/* Spins. */
void ena_shim_udelay(u64 us);

#define ENA_MSLEEP(x) ena_shim_usleep((u64)(x) * 1000)
#define ENA_USLEEP(x) ena_shim_usleep(x)
#define ENA_UDELAY(x) ena_shim_udelay(x)
#define ENA_GET_SYSTEM_TIMEOUT(timeout_us) (ena_shim_uptime_us() + (timeout_us))
#define ENA_TIME_EXPIRE(timeout) ((timeout) < ena_shim_uptime_us())
#define ENA_MIGHT_SLEEP()

/* ena_com's locks are only taken by threads and are held across log calls, so
 * they are mutexes. The flags argument of the Linux irqsave variant is unused.
 */
typedef mutex_t ena_spinlock_t;

#define ENA_SPINLOCK_INIT(lock) mutex_init(&(lock))
#define ENA_SPINLOCK_DESTROY(lock) ENA_TOUCH(lock)
#define ENA_SPINLOCK_LOCK(lock, flags) (ENA_TOUCH(flags), mutex_lock(&(lock)))
#define ENA_SPINLOCK_UNLOCK(lock, flags)                                       \
  (ENA_TOUCH(flags), mutex_unlock(&(lock)))

/* A binary event with a timed wait. A signal that arrives before the wait is
 * kept. All-zero is the initial state.
 */
typedef struct ena_wait_event {
  mutex_t mutex;
  condvar_t cond;
  bool signalled;
} ena_wait_event_t;

/* Returns false on timeout. Consumes the signal. */
bool ena_shim_event_wait(ena_wait_event_t *event, u64 timeout_us);
void ena_shim_event_signal(ena_wait_event_t *event);
void ena_shim_event_clear(ena_wait_event_t *event);

#define ENA_WAIT_EVENT_INIT(event) memset(&(event), 0, sizeof(event))
#define ENA_WAIT_EVENT_WAIT(event, timeout_us)                                 \
  do {                                                                         \
    if (unlikely(!ena_shim_event_wait(&(event), (timeout_us))))                \
      ena_trc_err(NULL, "Timeout waiting for " #event "\n");                   \
  } while (0)
#define ENA_WAIT_EVENT_SIGNAL(event) ena_shim_event_signal(&(event))
#define ENA_WAIT_EVENT_CLEAR(event) ena_shim_event_clear(&(event))
#define ENA_WAIT_EVENTS_DESTROY(admin_queue) ENA_TOUCH(admin_queue)

/* Zeroed, physically contiguous memory for the device. The handle is the
 * virtual address. There is one NUMA domain, so node arguments are ignored.
 */
void *ena_shim_alloc_coherent(size_t size, size_t alignment, dma_addr_t *phys);
void ena_shim_free_coherent(void *virt);

#define ENA_MEM_ALLOC_COHERENT_ALIGNED(dmadev, size, virt, phys, handle,       \
                                       alignment)                              \
  do {                                                                         \
    dma_addr_t _phys;                                                          \
    ENA_TOUCH(dmadev);                                                         \
    (handle) = ena_shim_alloc_coherent((size), (alignment), &_phys);           \
    (virt) = (handle);                                                         \
    (phys) = _phys;                                                            \
  } while (0)
#define ENA_MEM_ALLOC_COHERENT(dmadev, size, virt, phys, handle)               \
  ENA_MEM_ALLOC_COHERENT_ALIGNED(dmadev, size, virt, phys, handle,             \
                                 ENA_CACHE_LINE_SIZE)
#define ENA_MEM_ALLOC_COHERENT_NODE_ALIGNED(dmadev, size, virt, phys, handle,  \
                                            node, alignment)                   \
  do {                                                                         \
    ENA_TOUCH(node);                                                           \
    ENA_MEM_ALLOC_COHERENT_ALIGNED(dmadev, size, virt, phys, handle,           \
                                   alignment);                                 \
  } while (0)
#define ENA_MEM_ALLOC_COHERENT_NODE(dmadev, size, virt, phys, handle, node)    \
  ENA_MEM_ALLOC_COHERENT_NODE_ALIGNED(dmadev, size, virt, phys, handle, node,  \
                                      ENA_CACHE_LINE_SIZE)
#define ENA_MEM_FREE_COHERENT(dmadev, size, virt, phys, handle)                \
  (ENA_TOUCH(dmadev), ENA_TOUCH(size), ENA_TOUCH(virt), ENA_TOUCH(phys),       \
   ena_shim_free_coherent(handle))

#define ENA_MEM_ALLOC(dmadev, size) (ENA_TOUCH(dmadev), calloc(1, (size)))
#define ENA_MEM_ALLOC_NODE(dmadev, size, virt, node)                           \
  do {                                                                         \
    ENA_TOUCH(node);                                                           \
    (virt) = ENA_MEM_ALLOC(dmadev, size);                                      \
  } while (0)
#define ENA_MEM_FREE(dmadev, ptr, size)                                        \
  (ENA_TOUCH(dmadev), ENA_TOUCH(size), free(ptr))

/* Device registers. The kernel's mmio accessors are C++ only. The barrier
 * keeps the compiler from moving stores to queue memory behind a doorbell.
 */
static inline void ena_shim_write32(u32 value, volatile void *reg) {
  __asm__ __volatile__("" ::: "memory");
  *(volatile u32 *)reg = value;
}

static inline u32 ena_shim_read32(const volatile void *reg) {
  return *(const volatile u32 *)reg;
}

#define ENA_REG_WRITE32(bus, value, reg)                                       \
  (ENA_TOUCH(bus), ena_shim_write32((value), (reg)))
#define ENA_REG_WRITE32_RELAXED(bus, value, reg)                               \
  ENA_REG_WRITE32(bus, value, reg)
#define ENA_REG_READ32(bus, reg) (ENA_TOUCH(bus), ena_shim_read32(reg))
#define ENA_DB_SYNC(handle) ENA_TOUCH(handle)

/* The control path is not time critical, so every barrier is a full one: an
 * mfence, which is what upstream's mb() is on x86.
 */
void ena_shim_mb(void);

#define mb() ena_shim_mb()
#define dma_rmb() mb()
#define mmiowb()

#define READ_ONCE(var) (*((volatile __typeof__(var) *)(&(var))))
#define READ_ONCE8(var) READ_ONCE(var)
#define READ_ONCE16(var) READ_ONCE(var)

typedef struct ena_atomic32 {
  int32_t value;
} ena_atomic32_t;

#define ATOMIC32_INC(ptr)                                                      \
  ((void)__atomic_fetch_add(&(ptr)->value, 1, __ATOMIC_SEQ_CST))
#define ATOMIC32_DEC(ptr)                                                      \
  ((void)__atomic_fetch_sub(&(ptr)->value, 1, __ATOMIC_SEQ_CST))
#define ATOMIC32_SET(ptr, val)                                                 \
  __atomic_store_n(&(ptr)->value, (val), __ATOMIC_SEQ_CST)
#define ATOMIC32_READ(ptr) __atomic_load_n(&(ptr)->value, __ATOMIC_SEQ_CST)

/* The kernel's PCI enumeration stops at the first bus that has devices and
 * only follows the bridges below it. This registers the functions with one of
 * the given ids that it did not reach.
 */
void ena_shim_pci_enumerate(u16 vendor_id, const u16 *device_ids,
                            size_t nr_device_ids);

/* The RSS key ena_com installs when it allocates the key (ena.cc). */
void ena_rss_key_fill(void *key, size_t size);

#define ENA_RSS_FILL_KEY(key, size) ena_rss_key_fill(key, size)

#ifdef __cplusplus
}
#endif

#endif /* ENA_SHIM_H_ */
