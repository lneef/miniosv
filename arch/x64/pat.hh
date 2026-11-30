#pragma once

// Page Attribute Table setup, modelled on Linux (arch/x86/mm/pat/memtype.c).

namespace mmu {

// Boot cpu, once: decide whether the PAT is used.
void pat_bp_init();
// Every cpu: load the PAT MSR.
void pat_cpu_init();

} // namespace mmu
