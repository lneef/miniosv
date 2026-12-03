#include "pat.hh"
#include "cpuid.hh"
#include "msr.hh"
#include <array>
#include <osv/mmu.hh>

namespace mmu {

namespace {

// An array indexed by the values of an enum.
template <typename E, typename T, std::size_t N> struct enum_array {
  std::array<T, N> elements{};

  constexpr T &operator[](E e) { return elements[static_cast<std::size_t>(e)]; }
  constexpr const T &operator[](E e) const {
    return elements[static_cast<std::size_t>(e)];
  }
};

// Memory types as the PAT MSR encodes them.
enum class memtype : u8 {
  uc = 0,
  wc = 1,
  wt = 4,
  wp = 5,
  wb = 6,
  uc_minus = 7,
};

// The slots of the PAT, named after the pte bits that select them. PWT, PCD
// and PAT are bits 0, 1 and 2 of the slot number.
enum class pat_slot : u8 {
  none = 0,
  pwt = 1 << 0,
  pcd = 1 << 1,
  pcd_pwt = pcd | pwt,
  pat = 1 << 2,
  pat_pwt = pat | pwt,
  pat_pcd = pat | pcd,
  pat_pcd_pwt = pat | pcd | pwt,
};
constexpr std::size_t pat_slot_count = 8;

// Linux's layout.
constexpr auto layout = [] {
  using enum memtype;
  enum_array<pat_slot, memtype, pat_slot_count> layout;
  layout[pat_slot::none] = wb;
  layout[pat_slot::pwt] = wc;
  layout[pat_slot::pcd] = uc_minus;
  layout[pat_slot::pcd_pwt] = uc;
  layout[pat_slot::pat] = wb;
  layout[pat_slot::pat_pwt] = wp;
  layout[pat_slot::pat_pcd] = uc_minus;
  layout[pat_slot::pat_pcd_pwt] = wt;
  return layout;
}();

// The PAT MSR keeps slot n in byte n.
constexpr u64 pat_value = [] {
  u64 value = 0;
  for (std::size_t slot = 0; slot < pat_slot_count; slot++) {
    value |= u64(layout.elements[slot]) << (slot * 8);
  }
  return value;
}();

// The slot a caching mode selects.
constexpr auto cache_slot = [] {
  enum_array<mattr, pat_slot, mattr_count> slot;
  slot[mattr::wb] = pat_slot::none;
  slot[mattr::wc] = pat_slot::pwt;
  slot[mattr::uc] = pat_slot::pcd_pwt;
  return slot;
}();

static_assert(layout[cache_slot[mattr::wb]] == memtype::wb);
static_assert(layout[cache_slot[mattr::wc]] == memtype::wc);
static_assert(layout[cache_slot[mattr::uc]] == memtype::uc);
// make_pte() relies on both: a wb pte has no cache bits, and no mode needs
// the PAT bit, which is bit 7 of a 4K leaf but bit 12 of a large one.
static_assert(cache_slot[mattr::wb] == pat_slot::none);
static_assert(cache_slot[mattr::wc] < pat_slot::pat);
static_assert(cache_slot[mattr::uc] < pat_slot::pat);

// PWT and PCD are bits 0 and 1 of a slot number and bits 3 and 4 of a pte.
constexpr unsigned pte_pwt_shift = 3;

// Zero unless the boot cpu has PAT.
constinit u64 pat_msr_val = 0;

} // namespace

u64 cachemode2pte(mattr mode) { return u64(cache_slot[mode]) << pte_pwt_shift; }

void pat_bp_init() {
  if (processor::features().pat) {
    pat_msr_val = pat_value;
  }
}

void pat_cpu_init() {
  if (pat_msr_val) {
    processor::wrmsr(msr::IA32_PAT, pat_msr_val);
  }
}

} // namespace mmu
