//
// SvmRuntime.hpp — Ring-0 AMD-V (SVM) hypervisor runtime & XNU hv_trap bridge.
//
#ifndef AMDZENHV_SVM_RUNTIME_HPP
#define AMDZENHV_SVM_RUNTIME_HPP

#include <stdint.h>
#include <stddef.h>

#include "HvAbi.hpp"
#include "KernelSyms.hpp"
#include "SvmArch.hpp"

namespace svmrt {

struct HardwareInfo {
    bool     is_amd            = false;
    bool     has_svm           = false;
    bool     has_np            = false;
    bool     has_flush_by_asid = false;
    bool     has_decode_assist = false;
    bool     has_next_rip      = false;
    bool     has_xsave         = false;
    bool     svm_disabled_bios = false;
    bool     vm_cr_readable    = false;
    uint32_t svm_rev           = 0;
    uint32_t nasid             = 0;
    uint32_t svm_features      = 0;
    uint32_t ncpus             = 0;
    uint64_t vm_cr_raw         = 0;
    uint64_t host_xcr0         = 1;
    uint64_t host_cr4_mask     = 0x00000000000007ffull;
    uint32_t host_mxcsr_mask   = 0x0000ffbfu;
    uint32_t xsave_copy_bytes  = hvabi::kFpStateSize;
};

struct RuntimeStats {
    uint64_t active_vms;
    uint64_t active_vcpus;
    uint64_t vmexits_total;
    uint64_t vmexits_npf;
    uint64_t vmexits_io;
    uint64_t vmexits_msr;
    uint64_t vmexits_cpuid;
    uint64_t vmexits_intr;
    uint64_t vmexits_hlt;
    uint64_t vmexits_invalid;
};

// Probes AMD CPUID SVM capabilities and MSR_VM_CR across all online CPUs (read-only).
bool probeHardware(HardwareInfo &info, char *reason_buf, size_t reason_len);

// Initializes per-CPU SVM HSAVE areas, enables EFER.SVME on all CPUs, attaches to
// XNU hv_traps/hv_callbacks, and sets *hv_support_available = 1.
// Returns false on any preflight failure without modifying XNU state.
bool startRuntime(const HardwareInfo &hw,
                  const ksyms::HvKernelSyms &syms,
                  char *reason_buf,
                  size_t reason_len);

// Returns true once XNU traps/callbacks have been registered (kext must stay pinned).
bool isRegistered();

// Copies live telemetry counters for sysctl/IORegistry.
void getStats(RuntimeStats &out);

} // namespace svmrt

#endif // AMDZENHV_SVM_RUNTIME_HPP
