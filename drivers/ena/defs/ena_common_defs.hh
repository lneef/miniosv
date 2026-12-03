/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#pragma once

// What the definitions of the registers, the admin commands and the
// descriptors share.

#include <cassert>
#include <concepts>
#include <limits>
#include <type_traits>

#include <osv/types.h>

namespace ena {

// The integer a device layout holds for an enumerator.
template <class E>
  requires std::is_enum_v<E>
constexpr std::underlying_type_t<E> to_underlying(E e) {
  return static_cast<std::underlying_type_t<E>>(e);
}

// The bit an enumerator numbers in a 32-bit bitmap.
template <class E>
  requires std::is_enum_v<E>
constexpr u32 bit_of(E nr) {
  return u32{1} << to_underlying(nr);
}

// What a field takes: an integer or an enumerator.
template <class V>
concept field_value = std::integral<V> || std::is_enum_v<V>;

// Bits high..low of a register or descriptor word of type T.
template <std::unsigned_integral T> struct field {
  constexpr field(unsigned high, unsigned low)
      : mask(T((ones >> (bits - 1 - high)) & (ones << low))), shift(low),
        width(high - low + 1) {
    // A range outside of T does not compile for a constexpr field.
    assert(low <= high && high < bits);
  }
  constexpr explicit field(unsigned bit) : field(bit, bit) {}

  // The field's value in `word`.
  constexpr T get(T word) const { return T((word & mask) >> shift); }

  // `value` at the field's position. Bits that do not fit are dropped.
  template <field_value V> constexpr T prep(V value) const {
    return T((static_cast<T>(value) << shift) & mask);
  }

  T mask;
  unsigned shift;
  unsigned width;

private:
  static constexpr unsigned bits = std::numeric_limits<T>::digits;
  static constexpr T ones = std::numeric_limits<T>::max();
};

static_assert(field<u32>{0}.mask == 0x1 && field<u32>{31}.mask == 0x8000'0000);
static_assert(field<u32>{21, 16}.mask == 0x003f'0000);
static_assert(field<u32>{21, 16}.shift == 16 && field<u32>{21, 16}.width == 6);
static_assert(field<u32>{31, 0}.mask == 0xffff'ffff);
static_assert(field<u8>{7, 5}.mask == 0xe0 && field<u16>{11, 0}.mask == 0x0fff);
static_assert(field<u64>{47, 0}.mask == 0xffff'ffff'ffff);
static_assert(field<u32>{21, 16}.prep(0x2a) == 0x002a'0000);
static_assert(field<u32>{21, 16}.prep(0xff) == 0x003f'0000);
static_assert(field<u32>{21, 16}.get(0xff2a'ffff) == 0x2a);
static_assert(field<u8>{7, 5}.prep(2) == 0x40 &&
              field<u8>{7, 5}.get(0x5f) == 2);

// The version of the ENA specification the definitions are of.
inline constexpr unsigned spec_version_major = 2;
inline constexpr unsigned spec_version_minor = 0;

// ENA operates with 48-bit memory addresses.
struct mem_addr {
  u32 mem_addr_low;

  u16 mem_addr_high;

  // MBZ
  u16 reserved16;
};
static_assert(sizeof(mem_addr) == 8);

} // namespace ena
