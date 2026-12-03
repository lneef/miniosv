/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

#include <utility>

#include "ena_shim.h"

namespace ena {

// Zeroed, physically contiguous memory the device reads or writes. Empty
// until it is assigned an allocation, and empty if that allocation failed.
class dma_buf {
public:
  dma_buf() = default;

  explicit dma_buf(size_t bytes, size_t alignment = ENA_CACHE_LINE_SIZE) {
    _virt = ena_shim_alloc_coherent(bytes, alignment, &_phys);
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
    ena_shim_free_coherent(_virt);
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
