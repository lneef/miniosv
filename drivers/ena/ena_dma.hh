/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// Memory the device reads or writes, and its addresses as the device takes
// them.

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <utility>

#include <osv/contiguous_alloc.hh>
#include <osv/types.h>
#include <osv/virt_to_phys.hh>

namespace ena {

// The address of host memory that is handed to the device.
using dma_addr_t = u64;

// The device takes an address in two halves.
constexpr u32 lower_32_bits(dma_addr_t addr) { return u32(addr); }
constexpr u32 upper_32_bits(dma_addr_t addr) { return u32(addr >> 32); }

// What memory for the device is aligned to at least.
inline constexpr size_t cache_line_size = 64;

// Allocates zeroed, physically contiguous memory for the device.
inline void *dma_alloc(size_t bytes, size_t alignment, dma_addr_t *phys) {
  void *virt = memory::alloc_phys_contiguous_aligned(
      bytes, std::max(alignment, cache_line_size), false);

  if (!virt) {
    *phys = 0;
    return nullptr;
  }
  memset(virt, 0, bytes);
  *phys = mmu::virt_to_phys(virt);
  return virt;
}

inline void dma_free(void *virt) {
  if (virt)
    memory::free_phys_contiguous_aligned(virt);
}

// Owns zeroed, physically contiguous memory the device reads or writes.
class dma_buf {
public:
  dma_buf() = default;

  explicit dma_buf(size_t bytes, size_t alignment = cache_line_size) {
    _virt = dma_alloc(bytes, alignment, &_phys);
    // The buffer is empty if the allocation failed.
    _bytes = _virt ? bytes : 0;
  }

  dma_buf(dma_buf &&other) noexcept
      : _virt(std::exchange(other._virt, nullptr)),
        _phys(std::exchange(other._phys, 0)),
        _bytes(std::exchange(other._bytes, 0)) {}

  dma_buf &operator=(dma_buf &&other) noexcept {
    if (this != &other) {
      reset();
      _virt = std::exchange(other._virt, nullptr);
      _phys = std::exchange(other._phys, 0);
      _bytes = std::exchange(other._bytes, 0);
    }
    return *this;
  }

  ~dma_buf() { reset(); }

  void reset() {
    dma_free(_virt);
    _virt = nullptr;
    _phys = 0;
    _bytes = 0;
  }

  explicit operator bool() const { return _virt; }

  template <class T> T *as() const { return static_cast<T *>(_virt); }
  dma_addr_t phys() const { return _phys; }
  size_t bytes() const { return _bytes; }

private:
  void *_virt = nullptr;
  dma_addr_t _phys = 0;
  size_t _bytes = 0;
};

} // namespace ena
