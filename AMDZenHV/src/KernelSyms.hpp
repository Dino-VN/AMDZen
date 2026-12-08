//
// KernelSyms.hpp — Safe KASLR-verified XNU symbol resolver for _hv_* symbols.
//
// Reads LC_SYMTAB from /System/Library/Kernels/kernel via public BSD VFS KPIs
// (vnode_open / vn_rdwr / vnode_close), derives the KASLR slide from _IOLog,
// cross-checks it against _lck_mtx_lock, and resolves all XNU hv_support
// function and data symbols without linking com.apple.kpi.private.
//
#ifndef AMDZENHV_KERNEL_SYMS_HPP
#define AMDZENHV_KERNEL_SYMS_HPP

#include <stdint.h>
#include <mach/kern_return.h>

#include "HvAbi.hpp"

namespace ksyms {

struct HvKernelSyms {
    int64_t kaslr_slide = 0;

    int           *hv_support_available = nullptr;
    int          (*hv_get_support)(void) = nullptr;
    kern_return_t(*hv_set_traps)(uint32_t trap_type, const hvabi::HvTrapHandler *traps, unsigned count) = nullptr;
    void         (*hv_release_traps)(uint32_t trap_type) = nullptr;
    kern_return_t(*hv_set_callbacks)(hvabi::HvCallbacks callbacks) = nullptr;
    void         (*hv_release_callbacks)(void) = nullptr;
    void         (*hv_set_task_target)(void *target) = nullptr;
    void        *(*hv_get_task_target)(void) = nullptr;
    void         (*hv_set_thread_target)(void *target) = nullptr;
    void        *(*hv_get_thread_target)(void) = nullptr;
    int          (*hv_ast_pending)(void) = nullptr;
    int          (*hv_get_volatile_state)(int state) = nullptr;
    void         (*cpu_interrupt)(int cpu) = nullptr; // Optional: targeted single-CPU LAPIC IPI

    bool complete() const {
        return hv_support_available &&
               hv_get_support &&
               hv_set_traps &&
               hv_release_traps &&
               hv_set_callbacks &&
               hv_release_callbacks &&
               hv_set_task_target &&
               hv_get_task_target &&
               hv_set_thread_target &&
               hv_get_thread_target &&
               hv_ast_pending &&
               hv_get_volatile_state;
    }
};

// Resolves all XNU _hv_* symbols from /System/Library/Kernels/kernel (with fallback
// paths if needed). On failure, writes a concise reason string into reason_buf.
bool resolveHvSymbols(HvKernelSyms &out, char *reason_buf, size_t reason_len);

} // namespace ksyms

#endif // AMDZENHV_KERNEL_SYMS_HPP
