//
// SvmRuntime.cpp — Ring-0 AMD-V (SVM) hypervisor runtime & XNU hv_trap bridge.
//
#include "SvmRuntime.hpp"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <libkern/libkern.h>
#include <string.h>
#include <sys/systm.h>

#include "NptTable.hpp"
#include "VmcsTranslator.hpp"

// XNU exported private/unsupported helpers (same verified symbols as AMDZenPM/src/XnuPrivate.h)
extern "C" {
int cpu_number(void);
extern unsigned int real_ncpus;
void mp_rendezvous_no_intrs(void (*action_func)(void *), void *arg);
int rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi);
void svm_vmrun_trampoline(uint64_t guest_vmcb_pa, uint64_t host_vmcb_pa, svm::GuestGprs *gprs);
}

#define HVLOG(fmt, ...) IOLog("AMDZenHV: " fmt "\n", ##__VA_ARGS__)

namespace svmrt {

namespace {

constexpr uint32_t kMaxHostCpus = 128;

// ===========================================================================
// Low-level CPU / MSR / CR / FPU helpers
// ===========================================================================
inline void cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4]) {
    __asm__ volatile("cpuid"
                     : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                     : "a"(leaf), "c"(sub));
}

inline int rdmsrSafe(uint32_t msr, uint64_t &val) {
    uint32_t lo = 0, hi = 0;
    int rc = rdmsr_carefully(msr, &lo, &hi);
    if (rc != 0) return rc;
    val = (static_cast<uint64_t>(hi) << 32) | lo;
    return 0;
}

inline uint64_t rdmsrRaw(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline void wrmsrRaw(uint32_t msr, uint64_t val) {
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(static_cast<uint32_t>(val)),
                     "d"(static_cast<uint32_t>(val >> 32)) : "memory");
}

inline uint64_t rdtscRaw() {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline uint64_t readCr0() {
    uint64_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

inline void writeCr0(uint64_t v) {
    __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

inline uint64_t readCr2() {
    uint64_t v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

inline void writeCr2(uint64_t v) {
    __asm__ volatile("mov %0, %%cr2" : : "r"(v) : "memory");
}

inline uint64_t readCr4() {
    uint64_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

inline uint64_t xgetbv0() {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0u));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline void xsetbv0(uint64_t val) {
    __asm__ volatile("xsetbv" : : "c"(0u), "a"(static_cast<uint32_t>(val)),
                     "d"(static_cast<uint32_t>(val >> 32)) : "memory");
}

inline uint64_t saveFlagsCli() {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

inline void restoreFlags(uint64_t flags) {
    if (flags & (1ull << 9)) {
        __asm__ volatile("sti; nop" : : : "memory");
    }
}

inline void saveFpuState(void *buf, bool use_xsave) {
    if (use_xsave) {
        __asm__ volatile("xsave64 (%0)" : : "r"(buf), "a"(0xffffffffu), "d"(0xffffffffu) : "memory");
    } else {
        __asm__ volatile("fxsave64 (%0)" : : "r"(buf) : "memory");
    }
}

inline void restoreFpuState(const void *buf, bool use_xsave) {
    if (use_xsave) {
        __asm__ volatile("xrstor64 (%0)" : : "r"(buf), "a"(0xffffffffu), "d"(0xffffffffu) : "memory");
    } else {
        __asm__ volatile("fxrstor64 (%0)" : : "r"(buf) : "memory");
    }
}

inline uint64_t sanitizeXcr0(uint64_t val, uint64_t allowed_mask) {
    const uint64_t mask = allowed_mask ? allowed_mask : 1ull;
    uint64_t out = (val | 1ull) & mask;
    // Architectural XSETBV invariant: AVX (bit 2) requires SSE (bit 1)
    if ((out & (1ull << 2)) && !(out & (1ull << 1))) {
        out |= (1ull << 1);
    }
    // Architectural XSETBV invariant: AVX-512 bits 5..7 must all be set together with AVX
    constexpr uint64_t kAvx512Bits = (0x7ull << 5);
    if ((out & kAvx512Bits) && ((out & kAvx512Bits) != kAvx512Bits || !(out & (1ull << 2)))) {
        out &= ~kAvx512Bits;
    }
    return out ? out : 1ull;
}

// Sanitizes a guest FXSAVE/XSAVE buffer so fxrstor64/xrstor64 can never #GP in Ring 0.
void sanitizeGuestFpu(uint8_t *buf, uint64_t active_xcr0, bool use_xsave, uint32_t mxcsr_mask) {
    // MXCSR at offset 24: mask with host hardware MXCSR_MASK (0x0000ffff on Zen 3, preserving DAZ)
    uint32_t mxcsr = 0;
    memcpy(&mxcsr, buf + 24, sizeof(mxcsr));
    mxcsr &= (mxcsr_mask ? mxcsr_mask : 0x0000ffbfu);
    memcpy(buf + 24, &mxcsr, sizeof(mxcsr));

    if (use_xsave) {
        // XSAVE header at offset 512..575: mask XSTATE_BV to active_xcr0, clear XCOMP_BV & reserved bytes
        uint64_t xstate_bv = 0;
        memcpy(&xstate_bv, buf + 512, sizeof(xstate_bv));
        xstate_bv &= active_xcr0;
        memcpy(buf + 512, &xstate_bv, sizeof(xstate_bv));
        memset(buf + 520, 0, 56);
    }
}

// Initializes a clean reset FXSAVE/XSAVE buffer (FCW=0x037f, MXCSR=0x1f80).
void initDefaultFpu(uint8_t *buf) {
    memset(buf, 0, hvabi::kFpStateSize);
    uint16_t fcw = 0x037fu;
    uint32_t mxcsr = 0x1f80u;
    memcpy(buf + 0, &fcw, sizeof(fcw));
    memcpy(buf + 24, &mxcsr, sizeof(mxcsr));
}

// ===========================================================================
// Physically contiguous 4KB-aligned buffer helper
// ===========================================================================
struct PhysBuf {
    IOBufferMemoryDescriptor *desc = nullptr;
    void                     *va   = nullptr;
    uint64_t                  pa   = 0;
    size_t                    size = 0;

    bool alloc(size_t bytes) {
        free();
        desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous,
            bytes,
            0x0000FFFFFFFFF000ull);
        if (!desc) return false;
        if (desc->prepare() != kIOReturnSuccess) {
            desc->release();
            desc = nullptr;
            return false;
        }
        va = desc->getBytesNoCopy();
        IOByteCount seg_len = 0;
        pa = desc->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
        if (!va || !pa || seg_len < bytes) {
            free();
            return false;
        }
        size = bytes;
        memset(va, 0, bytes);
        return true;
    }

    void free() {
        if (desc) {
            desc->complete();
            desc->release();
            desc = nullptr;
        }
        va = nullptr;
        pa = 0;
        size = 0;
    }
};

// NPT PageAllocator backed by IOBufferMemoryDescriptor (4KB physically aligned)
bool nptAllocPage(void * /*ctx*/, npt::PageHandle &out) {
    auto *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        4096,
        0x0000FFFFFFFFF000ull);
    if (!desc) return false;
    if (desc->prepare() != kIOReturnSuccess) {
        desc->release();
        return false;
    }
    void *va = desc->getBytesNoCopy();
    IOByteCount seg_len = 0;
    uint64_t pa = desc->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
    if (!va || !pa || seg_len < 4096) {
        desc->complete();
        desc->release();
        return false;
    }
    memset(va, 0, 4096);
    out.va     = static_cast<uint64_t *>(va);
    out.pa     = pa;
    out.cookie = desc;
    return true;
}

void nptFreePage(void * /*ctx*/, const npt::PageHandle &page) {
    auto *desc = static_cast<IOBufferMemoryDescriptor *>(page.cookie);
    if (desc) {
        desc->complete();
        desc->release();
    }
}

// ===========================================================================
// Per-CPU SVM State & Global Runtime State
// ===========================================================================
struct PerCpuSvm {
    PhysBuf hsave;
    PhysBuf host_vmcb;
    bool    enabled = false;
};

HardwareInfo        gHw{};
ksyms::HvKernelSyms gSyms{};
PerCpuSvm           gCpuSvm[kMaxHostCpus];
uint32_t            gNumCpus      = 0;
int                 gRegistered   = 0;
int                 gSuspended    = 0;
int32_t             gInVmrun      = 0;
uint32_t            gResumeEpoch  = 0;
uint32_t            gNextAsid     = 1;
IOLock             *gGlobalLock   = nullptr;

// Telemetry counters (atomic)
RuntimeStats        gStats{};

inline void incStat(uint64_t &field) {
    __atomic_fetch_add(&field, 1ull, __ATOMIC_RELAXED);
}

inline void decStat(uint64_t &field) {
    __atomic_fetch_sub(&field, 1ull, __ATOMIC_RELAXED);
}

// ===========================================================================
// VM & vCPU Structures
// ===========================================================================
struct MappedRegion {
    uint64_t            gpa;
    uint64_t            size;
    IOMemoryDescriptor *desc;
    MappedRegion       *next;
};

struct VmSpace {
    bool          in_use   = false;
    uint64_t      root_pa  = 0;
    uint64_t      npt_gen  = 0;
    npt::NptTable npt;
    MappedRegion *regions  = nullptr;

    void destroy() {
        __atomic_store_n(&root_pa, 0ull, __ATOMIC_RELEASE);
        MappedRegion *r = regions;
        while (r) {
            MappedRegion *next = r->next;
            if (r->desc) {
                r->desc->complete();
                r->desc->release();
            }
            IOFree(r, sizeof(MappedRegion));
            r = next;
        }
        regions = nullptr;
        npt.destroy();
        __atomic_store_n(&npt_gen, 0ull, __ATOMIC_RELEASE);
        in_use = false;
    }
};

struct VmInstance;

struct VcpuInstance {
    VmInstance        *vm             = nullptr;
    uint32_t           id             = 0;
    uint32_t           space_id       = 0;
    uint32_t           asid           = 1;
    uint64_t           last_npt_gen   = 0;
    uint64_t           guest_tsc_aux  = 0;
    uint64_t           guest_xcr0     = 1;
    uint64_t           guest_cr4_shad = 0;
    uint64_t           apic_gpa       = 0xfee00000ull;
    int                last_cpu       = -1;
    int                run_cpu        = -1;
    uint32_t           resume_epoch   = 0;
    int                kicked         = 0;
    int                running        = 0;
    int                destroyed      = 0;
    bool               fpu_dirty      = true;
    bool               pending_cpuid_filter = false;
    uint32_t           last_cpuid_leaf      = 0;
    uint32_t           last_cpuid_subleaf   = 0;
    svm::GuestGprs     gprs{};
    PhysBuf            vmcb_buf;
    PhysBuf            iopm_buf;
    PhysBuf            msrpm_buf;
    PhysBuf            host_fpu_buf;
    PhysBuf            guest_fpu_buf;

    hvabi::VcpuRwInterface *rw = nullptr;
    hvabi::VcpuRoInterface *ro = nullptr;
    uint8_t *fp_rw             = nullptr;
    uint8_t *fp_ro             = nullptr;

    svm::Vmcb *vmcb() { return static_cast<svm::Vmcb *>(vmcb_buf.va); }
};

struct VmInstance {
    IOLock                   *lock           = nullptr;
    task_t                    owner_task     = nullptr;
    uint64_t                  vm_flags       = 0;
    int32_t                   refcount       = 1;
    int                       task_destroyed = 0;
    int                       destroying     = 0;

    IOBufferMemoryDescriptor *rw_desc       = nullptr;
    IOMemoryMap              *rw_map        = nullptr;
    IOBufferMemoryDescriptor *ro_desc       = nullptr;
    IOMemoryMap              *ro_map        = nullptr;
    IOBufferMemoryDescriptor *comm_desc     = nullptr;
    IOMemoryMap              *comm_map      = nullptr;

    uint8_t                  *rw_kva        = nullptr;
    uint8_t                  *ro_kva        = nullptr;
    hvabi::VmCommpage        *comm_kva      = nullptr;

    VmSpace                   spaces[hvabi::kMaxSpaces];
    VcpuInstance             *vcpus[hvabi::kMaxVcpus];
};

void destroyVcpuInternal(VcpuInstance *vc);
void destroyVmInternal(VmInstance *vm);
void kickPhysicalCpus(uint64_t cpu_mask);

// ===========================================================================
// Per-CPU SVM Rendezvous Actions
// ===========================================================================
struct ProbeVmCrCtx {
    uint64_t vm_cr;
    int      any_error;
    int      any_disabled;
};

void rendezvousProbeVmCr(void *arg) {
    auto *ctx = static_cast<ProbeVmCrCtx *>(arg);
    uint64_t v = 0;
    if (rdmsrSafe(svm::kMsrVmCr, v) != 0) {
        __atomic_store_n(&ctx->any_error, 1, __ATOMIC_RELAXED);
        return;
    }
    if (cpu_number() == 0) {
        ctx->vm_cr = v;
    }
    if (v & svm::kVmCrSvmDis) {
        __atomic_store_n(&ctx->any_disabled, 1, __ATOMIC_RELAXED);
    }
}

struct EnableSvmCtx {
    int any_failed;
};

void rendezvousEnableSvm(void *arg) {
    auto *ctx = static_cast<EnableSvmCtx *>(arg);
    const int cpu = cpu_number();
    if (cpu < 0 || static_cast<uint32_t>(cpu) >= gNumCpus || !gCpuSvm[cpu].hsave.pa) {
        __atomic_store_n(&ctx->any_failed, 1, __ATOMIC_RELAXED);
        return;
    }
    uint64_t vm_cr = 0;
    if (rdmsrSafe(svm::kMsrVmCr, vm_cr) != 0 || (vm_cr & svm::kVmCrSvmDis)) {
        __atomic_store_n(&ctx->any_failed, 1, __ATOMIC_RELAXED);
        return;
    }
    uint64_t efer = rdmsrRaw(svm::kMsrEfer);
    if ((efer & svm::kEferSvme) == 0) {
        wrmsrRaw(svm::kMsrEfer, efer | svm::kEferSvme);
    }
    wrmsrRaw(svm::kMsrVmHsavePa, gCpuSvm[cpu].hsave.pa);
    gCpuSvm[cpu].enabled = true;
}

void rendezvousNoop(void * /*arg*/) {
    // Physical IPI delivered -> forces VMEXIT_INTR on any CPU currently inside VMRUN!
}

void kickPhysicalCpus(uint64_t cpu_mask) {
    if (cpu_mask == 0) return;
    if (gSyms.cpu_interrupt) {
        // Send targeted single-CPU LAPIC AST IPIs only to cores currently in VMRUN,
        // avoiding an all-CPU stop-the-world mp_rendezvous_no_intrs() barrier!
        while (cpu_mask) {
            const uint32_t c = static_cast<uint32_t>(__builtin_ctzll(cpu_mask));
            cpu_mask &= (cpu_mask - 1ull);
            if (c < gNumCpus) {
                gSyms.cpu_interrupt(static_cast<int>(c));
            }
        }
    } else {
        mp_rendezvous_no_intrs(rendezvousNoop, nullptr);
    }
}

uint32_t allocAsid() {
    if (!gGlobalLock) return 1;
    IOLockLock(gGlobalLock);
    uint32_t id = gNextAsid++;
    if (gNextAsid >= gHw.nasid || gNextAsid == 0) {
        gNextAsid = 1;
    }
    IOLockUnlock(gGlobalLock);
    return id ? id : 1u;
}

// ===========================================================================
// Helper: allocate & map shared user/kernel IOBufferMemoryDescriptor
// ===========================================================================
bool allocAndMapShared(task_t task, size_t size, bool read_only,
                       IOBufferMemoryDescriptor *&out_desc,
                       IOMemoryMap *&out_map,
                       uint8_t *&out_kva,
                       uint64_t &out_uva) {
    out_desc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        kIODirectionInOut | kIOMemoryKernelUserShared,
        size,
        hvabi::kPageSize);
    if (!out_desc) return false;
    if (out_desc->prepare() != kIOReturnSuccess) {
        out_desc->release();
        out_desc = nullptr;
        return false;
    }
    out_kva = static_cast<uint8_t *>(out_desc->getBytesNoCopy());
    if (!out_kva) {
        out_desc->complete();
        out_desc->release();
        out_desc = nullptr;
        return false;
    }
    memset(out_kva, 0, size);

    IOOptionBits map_opts = kIOMapAnywhere | (read_only ? kIOMapReadOnly : 0);
    out_map = out_desc->createMappingInTask(task, 0, map_opts);
    if (!out_map) {
        out_desc->complete();
        out_desc->release();
        out_desc = nullptr;
        out_kva = nullptr;
        return false;
    }
    out_uva = out_map->getAddress();
    return true;
}

void unmapAndFreeShared(IOBufferMemoryDescriptor *&desc, IOMemoryMap *&map) {
    if (map) {
        map->release();
        map = nullptr;
    }
    if (desc) {
        desc->complete();
        desc->release();
        desc = nullptr;
    }
}

// ===========================================================================
// vCPU & VM Cleanup (Refcounted VmInstance + Strict Thread-Owned VcpuInstance)
// ===========================================================================
inline void vmRetain(VmInstance *vm) {
    __atomic_fetch_add(&vm->refcount, 1, __ATOMIC_ACQ_REL);
}

void vmRelease(VmInstance *vm) {
    if (!vm) return;
    if (__atomic_sub_fetch(&vm->refcount, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }

    // Both the task and every VcpuInstance created on this VM are now gone.
    for (uint32_t s = 0; s < hvabi::kMaxSpaces; ++s) {
        if (vm->spaces[s].in_use) {
            vm->spaces[s].destroy();
        }
    }

    unmapAndFreeShared(vm->rw_desc, vm->rw_map);
    unmapAndFreeShared(vm->ro_desc, vm->ro_map);
    unmapAndFreeShared(vm->comm_desc, vm->comm_map);

    if (vm->lock) {
        IOLockFree(vm->lock);
        vm->lock = nullptr;
    }
    IOFree(vm, sizeof(VmInstance));
    decStat(gStats.active_vms);
}

void destroyVcpuInternal(VcpuInstance *vc) {
    if (!vc) return;
    if (__atomic_exchange_n(&vc->destroyed, 1, __ATOMIC_SEQ_CST) != 0) return;

    VmInstance *vm = vc->vm;
    if (vm && vm->lock) {
        IOLockLock(vm->lock);
        if (vc->id < hvabi::kMaxVcpus && vm->vcpus[vc->id] == vc) {
            vm->vcpus[vc->id] = nullptr;
        }
        IOLockUnlock(vm->lock);
    }

    vc->vmcb_buf.free();
    vc->iopm_buf.free();
    vc->msrpm_buf.free();
    vc->host_fpu_buf.free();
    vc->guest_fpu_buf.free();
    IOFree(vc, sizeof(VcpuInstance));
    decStat(gStats.active_vcpus);

    // Release this vCPU's reference on its parent VmInstance.
    vmRelease(vm);
}

void destroyVmInternal(VmInstance *vm) {
    if (!vm) return;
    if (__atomic_exchange_n(&vm->task_destroyed, 1, __ATOMIC_SEQ_CST) != 0) return;

    __atomic_store_n(&vm->destroying, 1, __ATOMIC_SEQ_CST);

    // Kick any vCPUs still inside VMRUN so they exit promptly.
    // NEVER free VcpuInstance here: each vCPU is owned exclusively by its thread's
    // hv_thread_target and freed once by trapVcpuDestroy() or cbThreadDestroy(),
    // which then releases its VmInstance reference via vmRelease().
    uint64_t kick_cpus = 0;
    if (vm->lock) IOLockLock(vm->lock);
    for (uint32_t i = 0; i < hvabi::kMaxVcpus; ++i) {
        VcpuInstance *vc = vm->vcpus[i];
        if (vc) {
            __atomic_store_n(&vc->kicked, 1, __ATOMIC_SEQ_CST);
            const int rcpu = __atomic_load_n(&vc->run_cpu, __ATOMIC_SEQ_CST);
            if (rcpu >= 0 && rcpu < 64) {
                kick_cpus |= (1ull << static_cast<uint32_t>(rcpu));
            }
        }
    }
    if (vm->lock) IOLockUnlock(vm->lock);

    kickPhysicalCpus(kick_cpus);
    vmRelease(vm);
}

// ===========================================================================
// XNU hv_task_trap Handlers (0..13)
// ===========================================================================
uint32_t trapVmCreate(void *target, uint64_t arg) {
    if (target != nullptr) return hvabi::kHvBusy;
    if (arg == 0) return hvabi::kHvBadArgument;
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)) return hvabi::kHvBusy;

    hvabi::VmCreateArgs req{};
    if (copyin(arg, &req, sizeof(req)) != 0 || req.info_out_uva == 0) {
        return hvabi::kHvBadArgument;
    }

    auto *vm = static_cast<VmInstance *>(IOMalloc(sizeof(VmInstance)));
    if (!vm) return hvabi::kHvNoResources;
    memset(vm, 0, sizeof(VmInstance));
    vm->lock = IOLockAlloc();
    vm->owner_task = current_task();
    vm->vm_flags = req.flags;
    vm->refcount = 1; // Owned by task until trapVmDestroy / cbTaskDestroy
    if (!vm->lock) {
        IOFree(vm, sizeof(VmInstance));
        return hvabi::kHvNoResources;
    }

    // Initialize default address space 0 (4-level AMD NPT)
    npt::PageAllocator alloc{ nullptr, nptAllocPage, nptFreePage };
    if (!vm->spaces[0].npt.init(alloc)) {
        IOLockFree(vm->lock);
        IOFree(vm, sizeof(VmInstance));
        return hvabi::kHvNoResources;
    }
    vm->spaces[0].root_pa = vm->spaces[0].npt.rootPa();
    vm->spaces[0].npt_gen = vm->spaces[0].npt.generation();
    vm->spaces[0].in_use = true;

    uint64_t rw_uva = 0, ro_uva = 0, comm_uva = 0;
    uint8_t *comm_bytes = nullptr;
    if (!allocAndMapShared(vm->owner_task, hvabi::kRwTotalBytes, false, vm->rw_desc, vm->rw_map, vm->rw_kva, rw_uva) ||
        !allocAndMapShared(vm->owner_task, hvabi::kRoTotalBytes, true,  vm->ro_desc, vm->ro_map, vm->ro_kva, ro_uva) ||
        !allocAndMapShared(vm->owner_task, hvabi::kPageSize,     true,  vm->comm_desc, vm->comm_map, comm_bytes, comm_uva)) {
        vm->spaces[0].destroy();
        unmapAndFreeShared(vm->rw_desc, vm->rw_map);
        unmapAndFreeShared(vm->ro_desc, vm->ro_map);
        unmapAndFreeShared(vm->comm_desc, vm->comm_map);
        IOLockFree(vm->lock);
        IOFree(vm, sizeof(VmInstance));
        return hvabi::kHvNoResources;
    }

    vm->comm_kva = reinterpret_cast<hvabi::VmCommpage *>(comm_bytes);
    vm->comm_kva->tsc_base   = rdtscRaw();
    vm->comm_kva->tsc_offset = 0;
    vm->comm_kva->generation = 1; // Non-zero required by hv_vmx_tsc_clock!

    // Populate VcpuInterfaceInfo (exact 280-byte Hypervisor.framework layout)
    hvabi::VcpuInterfaceInfo info{};
    info.fpstate_rw_offset = hvabi::kRwFpOffset;
    info.fpstate_ro_offset = hvabi::kRoFpOffset;
    info.fpstate_size      = hvabi::kFpStateSize;
    info.msr_ro_offset     = hvabi::kRoMsrOffset;
    info.msr_ro_stride     = hvabi::kMsrRoStride;
    vmx::populateCapabilities(info, readCr4() | 0x00000000003727ffull);
    info.vcpu_rw_interface = rw_uva;
    info.vcpu_ro_interface = ro_uva;
    info.vm_commpage       = comm_uva;

    if (copyout(&info, req.info_out_uva, sizeof(info)) != 0) {
        vm->spaces[0].destroy();
        unmapAndFreeShared(vm->rw_desc, vm->rw_map);
        unmapAndFreeShared(vm->ro_desc, vm->ro_map);
        unmapAndFreeShared(vm->comm_desc, vm->comm_map);
        IOLockFree(vm->lock);
        IOFree(vm, sizeof(VmInstance));
        return hvabi::kHvFault;
    }

    gSyms.hv_set_task_target(vm);
    incStat(gStats.active_vms);
    return hvabi::kHvSuccess;
}

uint32_t trapVmDestroy(void *target, uint64_t /*arg*/) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm) return hvabi::kHvBadArgument;

    // Match Apple Hypervisor.framework: refuse hv_vm_destroy() while vCPUs still exist,
    // and serialize against concurrent trapVcpuCreate() via vm->lock.
    IOLockLock(vm->lock);
    if (__atomic_load_n(&vm->refcount, __ATOMIC_ACQUIRE) > 1) {
        IOLockUnlock(vm->lock);
        return hvabi::kHvBusy;
    }
    __atomic_store_n(&vm->destroying, 1, __ATOMIC_SEQ_CST);
    IOLockUnlock(vm->lock);

    gSyms.hv_set_task_target(nullptr);
    destroyVmInternal(vm);
    return hvabi::kHvSuccess;
}

uint32_t trapVmSpaceCreate(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm || arg == 0) return hvabi::kHvBadArgument;

    IOLockLock(vm->lock);
    uint32_t found = hvabi::kMaxSpaces;
    for (uint32_t i = 1; i < hvabi::kMaxSpaces; ++i) {
        if (!vm->spaces[i].in_use) {
            found = i;
            break;
        }
    }
    if (found >= hvabi::kMaxSpaces) {
        IOLockUnlock(vm->lock);
        return hvabi::kHvNoResources;
    }
    npt::PageAllocator alloc{ nullptr, nptAllocPage, nptFreePage };
    if (!vm->spaces[found].npt.init(alloc)) {
        IOLockUnlock(vm->lock);
        return hvabi::kHvNoResources;
    }
    vm->spaces[found].root_pa = vm->spaces[found].npt.rootPa();
    vm->spaces[found].npt_gen = vm->spaces[found].npt.generation();
    vm->spaces[found].in_use = true;
    IOLockUnlock(vm->lock);

    if (copyout(&found, arg, sizeof(found)) != 0) {
        IOLockLock(vm->lock);
        vm->spaces[found].destroy();
        IOLockUnlock(vm->lock);
        return hvabi::kHvFault;
    }
    return hvabi::kHvSuccess;
}

uint32_t trapVmSpaceDestroy(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    const uint32_t asid = static_cast<uint32_t>(arg);
    if (!vm || asid == 0 || asid >= hvabi::kMaxSpaces) return hvabi::kHvBadArgument;

    IOLockLock(vm->lock);
    if (!vm->spaces[asid].in_use) {
        IOLockUnlock(vm->lock);
        return hvabi::kHvBadArgument;
    }
    vm->spaces[asid].destroy();
    IOLockUnlock(vm->lock);
    return hvabi::kHvSuccess;
}

uint32_t trapVmMap(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm || arg == 0) return hvabi::kHvBadArgument;

    hvabi::VmMapArgs req{};
    if (copyin(arg, &req, sizeof(req)) != 0) return hvabi::kHvBadArgument;
    if (req.asid >= hvabi::kMaxSpaces || req.size == 0 ||
        (req.uva & 0xfffu) || (req.gpa & 0xfffu) || (req.size & 0xfffu) ||
        req.gpa + req.size < req.gpa) {
        return hvabi::kHvBadArgument;
    }

    // Wire user pages via public IOKit IOMemoryDescriptor.
    // Match direction to requested permissions so read-only user mappings (e.g. PROT_READ ROM)
    // can be wired without requiring VM_PROT_WRITE.
    const IODirection dir = (req.flags & hvabi::kHvMemWrite) ? kIODirectionInOut : kIODirectionOut;
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(
        req.uva, req.size, dir, current_task());
    if (!desc) return hvabi::kHvNoResources;
    if (desc->prepare(dir) != kIOReturnSuccess) {
        desc->release();
        return hvabi::kHvError;
    }

    auto *reg = static_cast<MappedRegion *>(IOMalloc(sizeof(MappedRegion)));
    if (!reg) {
        desc->complete();
        desc->release();
        return hvabi::kHvNoResources;
    }
    reg->gpa  = req.gpa;
    reg->size = req.size;
    reg->desc = desc;
    reg->next = nullptr;

    IOLockLock(vm->lock);
    VmSpace &sp = vm->spaces[req.asid];
    if (!sp.in_use) {
        IOLockUnlock(vm->lock);
        desc->complete();
        desc->release();
        IOFree(reg, sizeof(MappedRegion));
        return hvabi::kHvBadArgument;
    }

    bool ok = true;
    uint64_t off = 0;
    while (off < req.size) {
        IOByteCount seg_len = 0;
        uint64_t hpa = desc->getPhysicalSegment(off, &seg_len, kIOMemoryMapperNone);
        if (!hpa || seg_len == 0) {
            ok = false;
            break;
        }
        uint64_t chunk = seg_len;
        if (chunk > req.size - off) chunk = req.size - off;
        // Map 4KB pages across the contiguous physical segment
        for (uint64_t p = 0; p < chunk; p += 4096) {
            if (!sp.npt.mapPage(req.gpa + off + p, hpa + p, req.flags)) {
                ok = false;
                break;
            }
        }
        if (!ok) break;
        off += chunk;
    }

    if (!ok) {
        sp.npt.unmapRange(req.gpa, off);
        IOLockUnlock(vm->lock);
        desc->complete();
        desc->release();
        IOFree(reg, sizeof(MappedRegion));
        return hvabi::kHvNoResources;
    }

    reg->next  = sp.regions;
    sp.regions = reg;
    __atomic_store_n(&sp.npt_gen, sp.npt.generation(), __ATOMIC_RELEASE);
    IOLockUnlock(vm->lock);
    return hvabi::kHvSuccess;
}

uint32_t trapVmUnmap(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm || arg == 0) return hvabi::kHvBadArgument;

    hvabi::VmMapArgs req{};
    if (copyin(arg, &req, sizeof(req)) != 0) return hvabi::kHvBadArgument;
    if (req.asid >= hvabi::kMaxSpaces || req.size == 0 ||
        (req.gpa & 0xfffu) || (req.size & 0xfffu) || req.gpa + req.size < req.gpa) {
        return hvabi::kHvBadArgument;
    }

    IOLockLock(vm->lock);
    VmSpace &sp = vm->spaces[req.asid];
    if (!sp.in_use) {
        IOLockUnlock(vm->lock);
        return hvabi::kHvBadArgument;
    }
    sp.npt.unmapRange(req.gpa, req.size);
    __atomic_store_n(&sp.npt_gen, sp.npt.generation(), __ATOMIC_RELEASE);

    // Release any wired MappedRegion fully contained within [gpa, gpa + size)
    MappedRegion **pp = &sp.regions;
    while (*pp) {
        MappedRegion *r = *pp;
        if (r->gpa >= req.gpa && (r->gpa + r->size) <= (req.gpa + req.size)) {
            *pp = r->next;
            if (r->desc) {
                r->desc->complete();
                r->desc->release();
            }
            IOFree(r, sizeof(MappedRegion));
        } else {
            pp = &r->next;
        }
    }
    bool any_running = false;
    for (uint32_t i = 0; i < hvabi::kMaxVcpus; ++i) {
        if (vm->vcpus[i] && __atomic_load_n(&vm->vcpus[i]->running, __ATOMIC_ACQUIRE)) {
            any_running = true;
            break;
        }
    }
    IOLockUnlock(vm->lock);
    if (any_running) {
        mp_rendezvous_no_intrs(rendezvousNoop, nullptr);
    }
    return hvabi::kHvSuccess;
}

uint32_t trapVmProtect(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm || arg == 0) return hvabi::kHvBadArgument;

    hvabi::VmMapArgs req{};
    if (copyin(arg, &req, sizeof(req)) != 0) return hvabi::kHvBadArgument;
    if (req.asid >= hvabi::kMaxSpaces || req.size == 0 ||
        (req.gpa & 0xfffu) || (req.size & 0xfffu) || req.gpa + req.size < req.gpa) {
        return hvabi::kHvBadArgument;
    }

    IOLockLock(vm->lock);
    VmSpace &sp = vm->spaces[req.asid];
    if (!sp.in_use) {
        IOLockUnlock(vm->lock);
        return hvabi::kHvBadArgument;
    }
    sp.npt.protectRange(req.gpa, req.size, req.flags);
    __atomic_store_n(&sp.npt_gen, sp.npt.generation(), __ATOMIC_RELEASE);
    bool any_running = false;
    for (uint32_t i = 0; i < hvabi::kMaxVcpus; ++i) {
        if (vm->vcpus[i] && __atomic_load_n(&vm->vcpus[i]->running, __ATOMIC_ACQUIRE)) {
            any_running = true;
            break;
        }
    }
    IOLockUnlock(vm->lock);
    if (any_running) {
        mp_rendezvous_no_intrs(rendezvousNoop, nullptr);
    }
    return hvabi::kHvSuccess;
}

uint32_t trapVmSyncTsc(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm || !vm->comm_kva) return hvabi::kHvBadArgument;
    IOLockLock(vm->lock);
    uint32_t gen = vm->comm_kva->generation;
    vm->comm_kva->generation = 0;
    __sync_synchronize();
    vm->comm_kva->tsc_base   = rdtscRaw();
    vm->comm_kva->tsc_offset = arg;
    __sync_synchronize();
    vm->comm_kva->generation = (gen + 1u) ? (gen + 1u) : 1u;
    IOLockUnlock(vm->lock);
    return hvabi::kHvSuccess;
}

uint32_t trapVmUnsupported(void * /*target*/, uint64_t /*arg*/) {
    return hvabi::kHvUnsupported;
}

uint32_t trapVcpuCreate(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm || arg == 0) return hvabi::kHvBadArgument;
    if (gSyms.hv_get_thread_target() != nullptr) return hvabi::kHvBusy;

    hvabi::VcpuCreateArgs req{};
    if (copyin(arg, &req, sizeof(req)) != 0 || req.vcpuid_out_uva == 0) {
        return hvabi::kHvBadArgument;
    }

    auto *vc = static_cast<VcpuInstance *>(IOMalloc(sizeof(VcpuInstance)));
    if (!vc) return hvabi::kHvNoResources;
    memset(vc, 0, sizeof(VcpuInstance));
    // Re-initialize non-zero defaults cleared by memset (XCR0 bit 0 MUST always be 1!)
    vc->guest_xcr0 = 1ull;
    vc->apic_gpa   = 0xfee00000ull;
    vc->last_cpu   = -1;
    vc->run_cpu    = -1;
    vc->fpu_dirty  = true;

    if (!vc->vmcb_buf.alloc(4096) ||
        !vc->iopm_buf.alloc(svm::kIopmBytes) ||
        !vc->msrpm_buf.alloc(svm::kMsrpmBytes) ||
        !vc->host_fpu_buf.alloc(hvabi::kFpStateSize) ||
        !vc->guest_fpu_buf.alloc(hvabi::kFpStateSize)) {
        vc->vmcb_buf.free();
        vc->iopm_buf.free();
        vc->msrpm_buf.free();
        vc->host_fpu_buf.free();
        vc->guest_fpu_buf.free();
        IOFree(vc, sizeof(VcpuInstance));
        return hvabi::kHvNoResources;
    }

    // Intercept all I/O ports & all MSRs by default
    memset(vc->iopm_buf.va, 0xff, svm::kIopmBytes);
    memset(vc->msrpm_buf.va, 0xff, svm::kMsrpmBytes);
    initDefaultFpu(static_cast<uint8_t *>(vc->guest_fpu_buf.va));

    IOLockLock(vm->lock);
    if (__atomic_load_n(&vm->destroying, __ATOMIC_ACQUIRE) != 0) {
        IOLockUnlock(vm->lock);
        vc->vmcb_buf.free();
        vc->iopm_buf.free();
        vc->msrpm_buf.free();
        vc->host_fpu_buf.free();
        vc->guest_fpu_buf.free();
        IOFree(vc, sizeof(VcpuInstance));
        return hvabi::kHvBusy;
    }
    uint32_t slot = hvabi::kMaxVcpus;
    for (uint32_t i = 0; i < hvabi::kMaxVcpus; ++i) {
        if (vm->vcpus[i] == nullptr) {
            slot = i;
            break;
        }
    }
    if (slot >= hvabi::kMaxVcpus) {
        IOLockUnlock(vm->lock);
        vc->vmcb_buf.free();
        vc->iopm_buf.free();
        vc->msrpm_buf.free();
        vc->host_fpu_buf.free();
        vc->guest_fpu_buf.free();
        IOFree(vc, sizeof(VcpuInstance));
        return hvabi::kHvNoResources;
    }

    vc->vm       = vm;
    vc->id       = slot;
    vc->space_id = 0;
    vc->asid     = allocAsid();
    vc->rw       = reinterpret_cast<hvabi::VcpuRwInterface *>(vm->rw_kva + slot * sizeof(hvabi::VcpuRwInterface));
    vc->ro       = reinterpret_cast<hvabi::VcpuRoInterface *>(vm->ro_kva + slot * sizeof(hvabi::VcpuRoInterface));
    vc->fp_rw    = vm->rw_kva + hvabi::kRwFpOffset + slot * hvabi::kFpStateSize;
    vc->fp_ro    = vm->ro_kva + hvabi::kRoFpOffset + slot * hvabi::kFpStateSize;
    memcpy(vc->fp_ro, vc->guest_fpu_buf.va, hvabi::kFpStateSize);

    const uint64_t ncr3 = vm->spaces[0].npt.rootPa();
    vc->last_npt_gen = vm->spaces[0].npt.generation();

    vmx::initVcpuState(*vc->rw, *vc->ro, *vc->vmcb(), vc->gprs,
                       vc->asid, vc->iopm_buf.pa, vc->msrpm_buf.pa, ncr3);

    vmRetain(vm);
    vm->vcpus[slot] = vc;
    incStat(gStats.active_vcpus);
    IOLockUnlock(vm->lock);

    if (copyout(&slot, req.vcpuid_out_uva, sizeof(slot)) != 0) {
        destroyVcpuInternal(vc);
        return hvabi::kHvFault;
    }

    gSyms.hv_set_thread_target(vc);
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuInterrupt(void *target, uint64_t arg) {
    auto *vm = static_cast<VmInstance *>(target);
    if (!vm) return hvabi::kHvBadArgument;

    uint64_t kick_cpus = 0;
    IOLockLock(vm->lock);
    for (uint32_t i = 0; i < hvabi::kMaxVcpus; ++i) {
        if ((arg & (1ull << i)) && vm->vcpus[i]) {
            VcpuInstance *vc = vm->vcpus[i];
            // SEQ_CST Dekker ordering paired with runVcpuCommon() storing run_cpu
            // before checking kicked: guarantees either runVcpuCommon sees kicked=1
            // prior to VMRUN, or we observe run_cpu >= 0 and send a targeted IPI.
            __atomic_store_n(&vc->kicked, 1, __ATOMIC_SEQ_CST);
            const int rcpu = __atomic_load_n(&vc->run_cpu, __ATOMIC_SEQ_CST);
            if (rcpu >= 0 && rcpu < 64) {
                kick_cpus |= (1ull << static_cast<uint32_t>(rcpu));
            }
        }
    }
    IOLockUnlock(vm->lock);

    kickPhysicalCpus(kick_cpus);
    return hvabi::kHvSuccess;
}

// ===========================================================================
// XNU hv_thread_trap Handlers (0..13)
// ===========================================================================
uint32_t runVcpuCommon(VcpuInstance *vc, bool has_deadline, uint64_t deadline) {
    if (!vc || !vc->vm || !vc->rw || !vc->ro) return hvabi::kHvBadArgument;
    VmInstance *vm = vc->vm;
    if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&vm->destroying, __ATOMIC_ACQUIRE)) {
        return hvabi::kHvBusy;
    }

    svm::Vmcb *vmcb = vc->vmcb();

    // Sync guest FPU write buffer if userspace called hv_vcpu_write_fpstate
    if (vc->rw->dirty_flags & hvabi::kDirtyFp) {
        memcpy(vc->guest_fpu_buf.va, vc->fp_rw, hvabi::kFpStateSize);
        vc->fpu_dirty = true;
    }
    if (vc->rw->dirty_flags & hvabi::kDirtyXcr0) {
        vc->fpu_dirty = true;
    }

    // Sync all dirty VMCS/GPR/MSR fields into VMCB (also runs sanitizeVmcb & updates clean bits)
    vmx::syncVmcsToVmcb(*vc->rw, *vmcb, vc->gprs, vc->guest_tsc_aux, vc->guest_xcr0,
                        vc->guest_cr4_shad, gHw.host_xcr0, gHw.host_cr4_mask);

    // Filter inconsistent CPUID feature bits written back by userspace VMM after CPUID exit
    if (vc->pending_cpuid_filter) {
        vc->pending_cpuid_filter = false;
        vmx::filterCpuidResult(vc->last_cpuid_leaf, vc->last_cpuid_subleaf, vc->gprs.rcx);
        vc->rw->regs[hvabi::kRegRcx] = vc->gprs.rcx;
    }

    // Protect APs (vcpu_id > 0) from executing the BIOS reset vector 0xfffffff0 if a
    // buggy VMM spuriously clears cpu->halted before SIPI (e.g. Google Android Emulator
    // hvf-all.c clearing cpu->halted=0 when CpuUsage/HangDetector wakes a halted AP).
    if (vmx::shouldSynthesizeApWaitForSipi(vc->id, *vmcb)) {
        hvabi::setSlotValue(*vc->rw, hvabi::kSlotRoExitReason, vmx::kReasonHlt);
        hvabi::setSlotValue(*vc->rw, hvabi::kSlotRoExitQualific, 0);
        hvabi::setSlotValue(*vc->rw, hvabi::kSlotRoVmExitInstrLen, 0);
        hvabi::setSlotValue(*vc->rw, hvabi::kSlotRoVmExitInstrInfo, 0);
        hvabi::setSlotValue(*vc->rw, hvabi::kSlotRoIdtVectorInfo, 0);
        hvabi::setSlotValue(*vc->rw, hvabi::kSlotRoIdtVectorErr, 0);
        return hvabi::kHvSuccess;
    }

    const uint64_t t_start = mach_absolute_time();
    __atomic_store_n(&vc->running, 1, __ATOMIC_RELEASE);

    uint32_t ret = hvabi::kHvSuccess;
    uint32_t intr_reentries = 0;
    bool unsynced_guest_state = false;
    auto abortBeforeVmrun = [&]() {
        if (unsynced_guest_state) {
            vmcb->control.exit_code     = svm::kExitIntr;
            vmcb->control.exit_int_info = 0;
            vmx::syncVmcbToVmcs(*vmcb, vc->gprs, vc->guest_tsc_aux,
                                vc->guest_xcr0, vc->guest_cr4_shad,
                                0, true, *vc->rw);
            unsynced_guest_state = false;
        }
        vmx::abortEntryBeforeVmrun(*vmcb, *vc->rw);
    };
    while (true) {
        if (__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&vm->destroying, __ATOMIC_ACQUIRE)) {
            abortBeforeVmrun();
            break;
        }
        if (has_deadline && mach_absolute_time() >= deadline) {
            abortBeforeVmrun();
            break;
        }
        if (__atomic_exchange_n(&vc->kicked, 0, __ATOMIC_ACQ_REL) != 0) {
            abortBeforeVmrun();
            break;
        }

        // Lock-free NPT root & generation check (avoids cross-vCPU vm->lock contention)
        const VmSpace &sp = vm->spaces[vc->space_id];
        const uint64_t ncr3 = __atomic_load_n(&sp.root_pa, __ATOMIC_ACQUIRE);
        const uint64_t gen  = __atomic_load_n(&sp.npt_gen, __ATOMIC_ACQUIRE);
        if (ncr3 == 0) {
            abortBeforeVmrun();
            ret = hvabi::kHvError;
            break;
        }

        if (vmcb->control.nested_cr3 != ncr3 || vmcb->control.nested_ctl != svm::kNestedCtlNpEnable) {
            vmcb->control.nested_cr3 = ncr3;
            vmcb->control.nested_ctl = svm::kNestedCtlNpEnable;
            vmcb->control.clean &= ~svm::kCleanNp;
        }
        if (gen != vc->last_npt_gen) {
            vmcb->control.tlb_control = gHw.has_flush_by_asid ? svm::kTlbFlushAsid : svm::kTlbFlushAll;
            vc->last_npt_gen = gen;
        }

        // ---- Critical section: interrupts disabled on current physical CPU ----
        const uint64_t saved_flags = saveFlagsCli();
        const int cpu = cpu_number();
        if (cpu < 0 || static_cast<uint32_t>(cpu) >= gNumCpus || !gCpuSvm[cpu].enabled) {
            restoreFlags(saved_flags);
            abortBeforeVmrun();
            ret = hvabi::kHvError;
            break;
        }
        // Flush ASID TLB and invalidate VMCB clean bits whenever vCPU migrates to a
        // different physical core or after host S3 resume (AMD APM Vol 2 §15.15.3).
        const uint32_t cur_epoch = __atomic_load_n(&gResumeEpoch, __ATOMIC_ACQUIRE);
        if (cpu != vc->last_cpu || cur_epoch != vc->resume_epoch) {
            vmcb->control.tlb_control = gHw.has_flush_by_asid ? svm::kTlbFlushAsid : svm::kTlbFlushAll;
            vmcb->control.clean       = 0;
            vc->last_cpu              = cpu;
            vc->resume_epoch          = cur_epoch;
        }

        // Publish run_cpu with SEQ_CST before checking kicked (Dekker pair with trapVcpuInterrupt)
        __atomic_store_n(&vc->run_cpu, cpu, __ATOMIC_SEQ_CST);
        if (gSyms.hv_ast_pending() != 0 ||
            __atomic_load_n(&vc->kicked, __ATOMIC_SEQ_CST) != 0 ||
            __atomic_load_n(&vm->destroying, __ATOMIC_ACQUIRE) != 0) {
            __atomic_store_n(&vc->run_cpu, -1, __ATOMIC_RELEASE);
            restoreFlags(saved_flags);
            __atomic_store_n(&vc->kicked, 0, __ATOMIC_RELEASE);
            abortBeforeVmrun();
            break;
        }

        __atomic_fetch_add(&gInVmrun, 1, __ATOMIC_ACQ_REL);

        // Save host CR0/CR2/TSC_AUX/XCR0/FPU
        const uint64_t host_cr0 = readCr0();
        if (host_cr0 & (1ull << 3)) {
            __asm__ volatile("clts" : : : "memory");
        }
        const uint64_t host_cr2 = readCr2();
        const uint64_t host_tsc_aux = rdmsrRaw(svm::kMsrTscAux);
        uint64_t host_xcr0 = 1;
        if (gHw.has_xsave) {
            host_xcr0 = xgetbv0();
        }
        saveFpuState(vc->host_fpu_buf.va, gHw.has_xsave);

        // Load guest FPU / XCR0 / TSC_AUX (enforce architectural XSETBV & XRSTOR invariants!)
        const uint64_t safe_gxcr0 = sanitizeXcr0(vc->guest_xcr0, gHw.host_xcr0);
        if (safe_gxcr0 != vc->guest_xcr0) {
            vc->guest_xcr0 = safe_gxcr0;
            vc->fpu_dirty  = true;
        }
        if (gHw.has_xsave && safe_gxcr0 != host_xcr0) {
            xsetbv0(safe_gxcr0);
        }
        if (vc->fpu_dirty) {
            sanitizeGuestFpu(static_cast<uint8_t *>(vc->guest_fpu_buf.va), safe_gxcr0,
                             gHw.has_xsave, gHw.host_mxcsr_mask);
            vc->fpu_dirty = false;
        }
        restoreFpuState(vc->guest_fpu_buf.va, gHw.has_xsave);
        wrmsrRaw(svm::kMsrTscAux, vc->guest_tsc_aux);

        // Enter guest!
        svm_vmrun_trampoline(vc->vmcb_buf.pa, gCpuSvm[cpu].host_vmcb.pa, &vc->gprs);

        // Save guest FPU / XCR0 / TSC_AUX and restore host state immediately
        vc->guest_tsc_aux = rdmsrRaw(svm::kMsrTscAux);
        if (gHw.has_xsave) {
            vc->guest_xcr0 = sanitizeXcr0(xgetbv0(), gHw.host_xcr0);
        }
        saveFpuState(vc->guest_fpu_buf.va, gHw.has_xsave);

        if (gHw.has_xsave && vc->guest_xcr0 != host_xcr0) {
            xsetbv0(host_xcr0);
        }
        restoreFpuState(vc->host_fpu_buf.va, gHw.has_xsave);
        wrmsrRaw(svm::kMsrTscAux, host_tsc_aux);
        writeCr2(host_cr2);
        if (host_cr0 & (1ull << 3)) {
            writeCr0(host_cr0);
        }

        __atomic_store_n(&vc->run_cpu, -1, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&gInVmrun, 1, __ATOMIC_ACQ_REL);
        restoreFlags(saved_flags);
        // ---- Interrupts re-enabled; host handles any pending IRQ/NMI now ----

        // Reset one-shot TLB flush & event injection; mark VMCB groups clean for next VMRUN
        vmcb->control.tlb_control = svm::kTlbDoNothing;
        vmcb->control.event_inj   = 0;
        vmcb->control.clean       = svm::kCleanAll;

        const uint64_t code = vmcb->control.exit_code;

        // Telemetry accounting
        incStat(gStats.vmexits_total);
        if (code == svm::kExitNpf)       incStat(gStats.vmexits_npf);
        else if (code == svm::kExitIoio) incStat(gStats.vmexits_io);
        else if (code == svm::kExitMsr)  incStat(gStats.vmexits_msr);
        else if (code == svm::kExitCpuid)incStat(gStats.vmexits_cpuid);
        else if (code == svm::kExitIntr || code == svm::kExitNmi) incStat(gStats.vmexits_intr);
        else if (code == svm::kExitHlt)  incStat(gStats.vmexits_hlt);
        else if (code == svm::kExitInvalid) {
            uint64_t inv_n = __atomic_fetch_add(&gStats.vmexits_invalid, 1ull, __ATOMIC_RELAXED);
            if (inv_n < 5) {
                HVLOG("VMEXIT_INVALID #%llu: rip=0x%llx cr0=0x%llx cr3=0x%llx cr4=0x%llx efer=0x%llx "
                      "cpl=%u cs=(sel=0x%x attr=0x%x lim=0x%x base=0x%llx) ss_attr=0x%x "
                      "dr6=0x%llx dr7=0x%llx g_pat=0x%llx asid=%u ncr3=0x%llx icpt1=0x%x icpt2=0x%x ev=0x%llx",
                      static_cast<unsigned long long>(inv_n + 1),
                      static_cast<unsigned long long>(vmcb->save.rip),
                      static_cast<unsigned long long>(vmcb->save.cr0),
                      static_cast<unsigned long long>(vmcb->save.cr3),
                      static_cast<unsigned long long>(vmcb->save.cr4),
                      static_cast<unsigned long long>(vmcb->save.efer),
                      static_cast<unsigned>(vmcb->save.cpl),
                      static_cast<unsigned>(vmcb->save.cs.selector),
                      static_cast<unsigned>(vmcb->save.cs.attrib),
                      static_cast<unsigned>(vmcb->save.cs.limit),
                      static_cast<unsigned long long>(vmcb->save.cs.base),
                      static_cast<unsigned>(vmcb->save.ss.attrib),
                      static_cast<unsigned long long>(vmcb->save.dr6),
                      static_cast<unsigned long long>(vmcb->save.dr7),
                      static_cast<unsigned long long>(vmcb->save.g_pat),
                      static_cast<unsigned>(vmcb->control.guest_asid),
                      static_cast<unsigned long long>(vmcb->control.nested_cr3),
                      static_cast<unsigned>(vmcb->control.intercept_misc1),
                      static_cast<unsigned>(vmcb->control.intercept_misc2),
                      static_cast<unsigned long long>(vmcb->control.event_inj));
            }
        }

        // Emulate non-masked CLTS / LMSW directly in kernel (Intel VMX never exits
        // on them when CR0_MASK doesn't cover TS/PE..TS, and QEMU's MOV_CR handler
        // assumes MOV CR0 from a GPR).
        if (code == svm::kExitWriteCr0 &&
            (vmcb->control.exit_int_info & vmx::kIrqValid) == 0 &&
            vmx::tryEmulateCr0WriteInKernel(*vmcb, *vc->rw)) {
            unsynced_guest_state = true;
            continue;
        }

        // Lookup leaf NPT PTE for NPF qualification
        uint64_t npt_pte = 0;
        if (code == svm::kExitNpf) {
            IOLockLock(vm->lock);
            npt_pte = vm->spaces[vc->space_id].npt.lookupPte(vmcb->control.exit_info2);
            IOLockUnlock(vm->lock);
        }

        const bool kick_or_ast = (gSyms.hv_ast_pending() != 0) ||
                                 (__atomic_load_n(&vc->kicked, __ATOMIC_ACQUIRE) != 0) ||
                                 (has_deadline && mach_absolute_time() >= deadline) ||
                                 (++intr_reentries >= 64);

        vmx::ExitAction act = vmx::syncVmcbToVmcs(*vmcb, vc->gprs, vc->guest_tsc_aux,
                                                  vc->guest_xcr0, vc->guest_cr4_shad,
                                                  npt_pte, kick_or_ast, *vc->rw);
        unsynced_guest_state = false;
        if (act.return_to_userspace) {
            if (code == svm::kExitCpuid) {
                vc->pending_cpuid_filter = true;
                vc->last_cpuid_leaf      = static_cast<uint32_t>(vmcb->save.rax);
                vc->last_cpuid_subleaf   = static_cast<uint32_t>(vc->gprs.rcx);
            }
            break;
        }
    }

    // Mirror updated guest FPU state to RO shared buffer for hv_vcpu_read_fpstate
    memcpy(vc->fp_ro, vc->guest_fpu_buf.va, gHw.xsave_copy_bytes);

    __atomic_store_n(&vc->running, 0, __ATOMIC_RELEASE);
    vc->ro->exec_time += (mach_absolute_time() - t_start);
    return ret;
}

uint32_t trapVcpuRun(void *target, uint64_t /*arg*/) {
    return runVcpuCommon(static_cast<VcpuInstance *>(target), false, 0);
}

uint32_t trapVcpuRunUntil(void *target, uint64_t arg) {
    return runVcpuCommon(static_cast<VcpuInstance *>(target), true, arg);
}

uint32_t trapVcpuInvalidateTlb(void *target, uint64_t /*arg*/) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc || !vc->vmcb()) return hvabi::kHvBadArgument;
    vc->vmcb()->control.tlb_control = gHw.has_flush_by_asid ? svm::kTlbFlushAsid : svm::kTlbFlushAll;
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuEnableMsr(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc || !vc->msrpm_buf.va) return hvabi::kHvBadArgument;
    const uint32_t msr = vmx::managedMsrIdToAddr(static_cast<uint32_t>(arg));
    if (msr == 0) return hvabi::kHvBadArgument;
    // Only allow native unintercepted access for MSRs safely switched by SVM;
    // keep unsafe MSRs intercepted so VMM handles them cleanly.
    if (vmx::isSafeNativeMsr(msr)) {
        bool wr_intercept = (msr == 0x00000010u); // Always trap WRMSR to IA32_TSC
        svm::msrpmSetIntercept(static_cast<uint8_t *>(vc->msrpm_buf.va), msr, false, wr_intercept);
    }
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuDisableMsr(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc || !vc->msrpm_buf.va) return hvabi::kHvBadArgument;
    const uint32_t msr = vmx::managedMsrIdToAddr(static_cast<uint32_t>(arg));
    if (msr == 0) return hvabi::kHvBadArgument;
    svm::msrpmSetIntercept(static_cast<uint8_t *>(vc->msrpm_buf.va), msr, true, true);
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuDestroy(void *target, uint64_t /*arg*/) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc) return hvabi::kHvBadArgument;
    gSyms.hv_set_thread_target(nullptr);
    destroyVcpuInternal(vc);
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuSetSpace(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    const uint32_t asid = static_cast<uint32_t>(arg);
    if (!vc || !vc->vm || asid >= hvabi::kMaxSpaces) return hvabi::kHvBadArgument;

    IOLockLock(vc->vm->lock);
    if (!vc->vm->spaces[asid].in_use) {
        IOLockUnlock(vc->vm->lock);
        return hvabi::kHvBadArgument;
    }
    vc->space_id = asid;
    vc->last_npt_gen = 0; // Force TLB flush on next VMRUN
    IOLockUnlock(vc->vm->lock);
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuReadVmcs(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    const uint32_t slot = static_cast<uint32_t>(arg);
    if (!vc || !vc->rw || slot >= hvabi::kSlotCount) return hvabi::kHvBadArgument;
    // Mark slot valid (current value is already synchronized in vc->rw->vmcs_slots[slot])
    vc->rw->vmcs_valid[slot >> 6] |= (1ull << (slot & 63u));
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuSetApicAddr(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc || arg == 0) return hvabi::kHvBadArgument;
    hvabi::VcpuSetApicAddrArgs req{};
    if (copyin(arg, &req, sizeof(req)) != 0) return hvabi::kHvBadArgument;
    vc->apic_gpa = req.gpa;
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuSetMsrAccess(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc || !vc->msrpm_buf.va) return hvabi::kHvBadArgument;
    const uint32_t msr_id = static_cast<uint32_t>(arg & 0xffffffffull);
    const uint32_t access = static_cast<uint32_t>(arg >> 32);
    const uint32_t msr = vmx::managedMsrIdToAddr(msr_id);
    if (msr == 0) return hvabi::kHvBadArgument;
    if (vmx::isSafeNativeMsr(msr)) {
        bool rd_icpt = (access & 1u) == 0;
        bool wr_icpt = ((access & 2u) == 0) || (msr == 0x00000010u);
        svm::msrpmSetIntercept(static_cast<uint8_t *>(vc->msrpm_buf.va), msr, rd_icpt, wr_icpt);
    }
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuReadDr(void *target, uint64_t /*arg*/) {
    auto *vc = static_cast<VcpuInstance *>(target);
    if (!vc || !vc->rw || !vc->ro) return hvabi::kHvBadArgument;
    vc->rw->regs[hvabi::kRegDr6] = vc->vmcb()->save.dr6;
    vc->ro->dr_valid |= 1u;
    return hvabi::kHvSuccess;
}

uint32_t trapVcpuGetCapWriteVmcs(void *target, uint64_t arg) {
    auto *vc = static_cast<VcpuInstance *>(target);
    const uint32_t slot = static_cast<uint32_t>(arg);
    if (!vc || !vc->ro || slot >= hvabi::kSlotCount) return hvabi::kHvBadArgument;
    vc->ro->vmcs_cap_mask0[slot] = 0ull;
    vc->ro->vmcs_cap_mask1[slot] = ~0ull;
    vc->ro->vmcs_cap_valid[slot >> 6] |= (1ull << (slot & 63u));
    return hvabi::kHvSuccess;
}

uint32_t trapThreadUnsupported(void * /*target*/, uint64_t /*arg*/) {
    return hvabi::kHvUnsupported;
}

// ===========================================================================
// XNU hv_callbacks_t Implementation
// ===========================================================================
void cbDispatch(void * /*vcpu*/) {
    // SVM VMCB is not CPU-pinned like Intel VMCS (no VMPTRLD/VMCLEAR needed across CPUs).
}

void cbPreempt(void * /*vcpu*/) {
    // Nothing to flush on context switch; VMRUN already ran VMSAVE/VMLOAD cleanly.
}

void cbSuspend() {
    __atomic_store_n(&gSuspended, 1, __ATOMIC_SEQ_CST);
    // Wait up to ~500 ms for any active VMRUN to exit cleanly before host sleep
    for (int i = 0; i < 500 && __atomic_load_n(&gInVmrun, __ATOMIC_ACQUIRE) > 0; ++i) {
        IOSleep(1);
    }
    for (uint32_t c = 0; c < gNumCpus; ++c) {
        gCpuSvm[c].enabled = false;
    }
}

void cbResume() {
    EnableSvmCtx ctx{ 0 };
    mp_rendezvous_no_intrs(rendezvousEnableSvm, &ctx);
    if (ctx.any_failed == 0) {
        __atomic_fetch_add(&gResumeEpoch, 1u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gSuspended, 0, __ATOMIC_SEQ_CST);
        HVLOG("SVM re-enabled across %u CPUs after wake", gNumCpus);
    } else {
        HVLOG("WARNING: SVM re-enable failed on wake; keeping VMs suspended");
    }
}

void cbThreadDestroy(void *vcpu) {
    destroyVcpuInternal(static_cast<VcpuInstance *>(vcpu));
}

void cbTaskDestroy(void *vm) {
    destroyVmInternal(static_cast<VmInstance *>(vm));
}

void cbVolatileState(void * /*vcpu*/, int /*flag*/) {}

const hvabi::HvTrapHandler kTaskTraps[hvabi::kTaskTrapCount] = {
    /*  0 */ trapVmCreate,
    /*  1 */ trapVmDestroy,
    /*  2 */ trapVmSpaceCreate,
    /*  3 */ trapVmSpaceDestroy,
    /*  4 */ trapVmMap,
    /*  5 */ trapVmUnmap,
    /*  6 */ trapVmProtect,
    /*  7 */ trapVmSyncTsc,
    /*  8 */ trapVmUnsupported,   // hv_vm_add_pio_notifier
    /*  9 */ trapVmUnsupported,   // hv_vm_remove_pio_notifier
    /* 10 */ trapVmUnsupported,   // hv_vm_apic_op
    /* 11 */ trapVmUnsupported,   // hv_vm_lapic_msi
    /* 12 */ trapVcpuCreate,
    /* 13 */ trapVcpuInterrupt,
};

const hvabi::HvTrapHandler kThreadTraps[hvabi::kThreadTrapCount] = {
    /*  0 */ trapVcpuRun,
    /*  1 */ trapVcpuRunUntil,
    /*  2 */ trapVcpuInvalidateTlb,
    /*  3 */ trapVcpuEnableMsr,
    /*  4 */ trapVcpuDisableMsr,
    /*  5 */ trapVcpuDestroy,
    /*  6 */ trapVcpuSetSpace,
    /*  7 */ trapVcpuReadVmcs,
    /*  8 */ trapThreadUnsupported, // hv_vmx_vcpu_set_shadow_access
    /*  9 */ trapVcpuSetApicAddr,
    /* 10 */ trapVcpuSetMsrAccess,
    /* 11 */ trapVcpuReadDr,
    /* 12 */ trapVcpuGetCapWriteVmcs,
    /* 13 */ trapThreadUnsupported, // hv_vcpu_apic_op
};

void setReason(char *buf, size_t len, const char *msg) {
    if (buf && len > 0) snprintf(buf, len, "%s", msg);
}

} // namespace

// ===========================================================================
// Public Runtime API
// ===========================================================================
bool probeHardware(HardwareInfo &info, char *reason_buf, size_t reason_len) {
    info = {};
    uint32_t r[4] = {};
    uint32_t r0[4] = {};
    cpuid(0, 0, r0);
    // "AuthenticAMD" -> EBX='Auth', EDX='enti', ECX='cAMD'
    info.is_amd = (r0[1] == 0x68747541u && r0[3] == 0x69746e65u && r0[2] == 0x444d4163u);
    if (!info.is_amd) {
        setReason(reason_buf, reason_len, "not-amd-cpu");
        return false;
    }

    cpuid(1, 0, r);
    const bool cpu_osxsave = ((r[2] & (1u << 27)) != 0) && ((readCr4() & (1ull << 18)) != 0);
    info.has_xsave = cpu_osxsave;
    if (cpu_osxsave) {
        // Use hardware-supported XCR0 mask from CPUID 0x0D.0 (e.g. 0x207 = x87|SSE|AVX|PKRU on Zen 3),
        // NOT just XNU's active xgetbv0 (0x7)! Linux guests enable CR4.PKE + XCR0.PKRU (bit 9)
        // based on CPUID, and stripping bit 9 breaks guest XSAVE signal frames!
        uint64_t xcr0_allowed = xgetbv0();
        uint32_t copy_bytes   = 512u;
        if (r0[0] >= 0xdu) {
            uint32_t rx[4] = {};
            cpuid(0xdu, 0, rx);
            const uint64_t hw_mask = (static_cast<uint64_t>(rx[3]) << 32) | rx[0];
            const uint32_t max_sz  = rx[2];
            if ((hw_mask & 1ull) && max_sz > 0 && max_sz <= hvabi::kFpStateSize) {
                xcr0_allowed = hw_mask;
                copy_bytes   = (max_sz + 63u) & ~63u;
            } else if (rx[1] > 0 && rx[1] <= hvabi::kFpStateSize) {
                copy_bytes = (rx[1] + 63u) & ~63u;
            }
        }
        if (copy_bytes < 512u) copy_bytes = 512u;
        if (copy_bytes > hvabi::kFpStateSize) copy_bytes = hvabi::kFpStateSize;
        info.host_xcr0        = xcr0_allowed | 1ull;
        info.xsave_copy_bytes = copy_bytes;
    } else {
        info.host_xcr0        = 1ull;
        info.xsave_copy_bytes = 512u;
    }

    // Build exact AMD host-supported CR4 mask from CPUID (explicitly excluding Intel VMXE/SMXE!)
    uint64_t cr4_mask = 0x00000000000007ffull; // VME..OSXMMEXCPT (bits 0..10)
    if (r[2] & (1u << 17)) cr4_mask |= (1ull << 17); // PCIDE
    if (r[2] & (1u << 26)) cr4_mask |= (1ull << 18); // OSXSAVE
    if (r0[0] >= 7) {
        uint32_t r7[4] = {};
        cpuid(7, 0, r7);
        if (r7[1] & (1u << 0))  cr4_mask |= (1ull << 16); // FSGSBASE
        if (r7[1] & (1u << 7))  cr4_mask |= (1ull << 20); // SMEP
        if (r7[1] & (1u << 20)) cr4_mask |= (1ull << 21); // SMAP
        if (r7[2] & (1u << 2))  cr4_mask |= (1ull << 11); // UMIP
        // Intentionally omit CR4.PKE (bit 22) to match CPUID 7.0 PKU masking and Intel
        // Coffee Lake AppleHV (prevents PKU=1 vs XCR0.PKRU=0 mismatch in QEMU HVF).
        if (r7[2] & (1u << 16)) cr4_mask |= (1ull << 12); // LA57
    }
    cr4_mask &= ~((1ull << 13) | (1ull << 14)); // Never allow Intel VMXE / SMXE in AMD VMCB
    info.host_cr4_mask = cr4_mask;

    // Query host hardware MXCSR_MASK from FXSAVE offset 28 (0x0000ffff on Zen 3)
    uint32_t mxcsr_mask = 0x0000ffbfu;
    {
        const uint64_t f = saveFlagsCli();
        const uint64_t cr0 = readCr0();
        if (cr0 & (1ull << 3)) {
            __asm__ volatile("clts" : : : "memory");
        }
        alignas(16) uint8_t fxbuf[512];
        memset(fxbuf, 0, sizeof(fxbuf));
        __asm__ volatile("fxsave64 (%0)" : : "r"(fxbuf) : "memory");
        if (cr0 & (1ull << 3)) {
            writeCr0(cr0);
        }
        restoreFlags(f);
        uint32_t hw_mask = 0;
        memcpy(&hw_mask, fxbuf + 28, sizeof(hw_mask));
        if (hw_mask != 0) {
            mxcsr_mask = hw_mask;
        }
    }
    info.host_mxcsr_mask = mxcsr_mask;

    cpuid(0x80000000u, 0, r);
    const uint32_t max_ext = r[0];
    if (max_ext < 0x8000000au) {
        setReason(reason_buf, reason_len, "no-svm-cpuid-leaf");
        return false;
    }

    cpuid(0x80000001u, 0, r);
    info.has_svm = (r[2] & (1u << 2)) != 0;
    if (!info.has_svm) {
        setReason(reason_buf, reason_len, "svm-not-supported");
        return false;
    }

    cpuid(0x8000000au, 0, r);
    info.svm_rev           = r[0] & 0xffu;
    info.nasid             = r[1];
    info.svm_features      = r[3];
    info.has_np            = (r[3] & svm::kSvmFeatNp) != 0;
    info.has_next_rip      = (r[3] & svm::kSvmFeatNextRip) != 0;
    info.has_flush_by_asid = (r[3] & svm::kSvmFeatFlushByAsid) != 0;
    info.has_decode_assist = (r[3] & svm::kSvmFeatDecodeAssist) != 0;
    info.ncpus             = real_ncpus;

    if (!info.has_np || info.nasid < 2) {
        setReason(reason_buf, reason_len, "npt-or-asid-missing");
        return false;
    }
    if (info.ncpus == 0 || info.ncpus > kMaxHostCpus) {
        setReason(reason_buf, reason_len, "unsupported-cpu-count");
        return false;
    }

    // Check MSR_VM_CR (0xC001_0114) across every logical CPU
    ProbeVmCrCtx pctx{ 0, 0, 0 };
    mp_rendezvous_no_intrs(rendezvousProbeVmCr, &pctx);
    info.vm_cr_readable    = (pctx.any_error == 0);
    info.vm_cr_raw         = pctx.vm_cr;
    info.svm_disabled_bios = (pctx.any_disabled != 0);

    if (!info.vm_cr_readable) {
        setReason(reason_buf, reason_len, "vm_cr-unreadable");
        return false;
    }
    if (info.svm_disabled_bios) {
        setReason(reason_buf, reason_len, "svm-disabled-in-bios");
        return false;
    }

    setReason(reason_buf, reason_len, "ok");
    return true;
}

bool startRuntime(const HardwareInfo &hw,
                  const ksyms::HvKernelSyms &syms,
                  char *reason_buf,
                  size_t reason_len) {
    if (__atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE)) {
        setReason(reason_buf, reason_len, "already-registered");
        return true;
    }
    if (!syms.complete()) {
        setReason(reason_buf, reason_len, "syms-incomplete");
        return false;
    }

    // Refuse if another hypervisor already enabled hv_support (e.g. real Intel Mac)
    if (syms.hv_get_support() != 0) {
        setReason(reason_buf, reason_len, "hv-support-already-active");
        return false;
    }

    gHw      = hw;
    gSyms    = syms;
    gNumCpus = hw.ncpus;
    gGlobalLock = IOLockAlloc();
    if (!gGlobalLock) {
        setReason(reason_buf, reason_len, "oom-global-lock");
        return false;
    }

    // Allocate 4KB HSAVE + 4KB host_vmcb per logical CPU
    for (uint32_t c = 0; c < gNumCpus; ++c) {
        if (!gCpuSvm[c].hsave.alloc(4096) || !gCpuSvm[c].host_vmcb.alloc(4096)) {
            for (uint32_t j = 0; j <= c; ++j) {
                gCpuSvm[j].hsave.free();
                gCpuSvm[j].host_vmcb.free();
            }
            IOLockFree(gGlobalLock);
            gGlobalLock = nullptr;
            setReason(reason_buf, reason_len, "oom-percpu-hsave");
            return false;
        }
    }

    // Enable EFER.SVME and program MSR_VM_HSAVE_PA on every logical CPU
    EnableSvmCtx ectx{ 0 };
    mp_rendezvous_no_intrs(rendezvousEnableSvm, &ectx);
    if (ectx.any_failed != 0) {
        for (uint32_t c = 0; c < gNumCpus; ++c) {
            gCpuSvm[c].hsave.free();
            gCpuSvm[c].host_vmcb.free();
        }
        IOLockFree(gGlobalLock);
        gGlobalLock = nullptr;
        setReason(reason_buf, reason_len, "svm-enable-failed");
        return false;
    }

    // Safely detach inert AppleHV traps/callbacks (zero live VMs because hv_support == 0)
    // and install AMDZenHV's native SVM handlers.
    gSyms.hv_release_traps(hvabi::kTrapTask);
    gSyms.hv_release_traps(hvabi::kTrapThread);
    gSyms.hv_release_callbacks();

    hvabi::HvCallbacks cbs{};
    cbs.dispatch        = cbDispatch;
    cbs.preempt         = cbPreempt;
    cbs.suspend         = cbSuspend;
    cbs.thread_destroy  = cbThreadDestroy;
    cbs.task_destroy    = cbTaskDestroy;
    cbs.volatile_state  = cbVolatileState;
    cbs.resume          = cbResume;
    cbs.memory_pressure = nullptr;

    kern_return_t kr_cb   = gSyms.hv_set_callbacks(cbs);
    kern_return_t kr_task = gSyms.hv_set_traps(hvabi::kTrapTask, kTaskTraps, hvabi::kTaskTrapCount);
    kern_return_t kr_thr  = gSyms.hv_set_traps(hvabi::kTrapThread, kThreadTraps, hvabi::kThreadTrapCount);
    if (kr_cb != KERN_SUCCESS || kr_task != KERN_SUCCESS || kr_thr != KERN_SUCCESS) {
        gSyms.hv_release_traps(hvabi::kTrapTask);
        gSyms.hv_release_traps(hvabi::kTrapThread);
        gSyms.hv_release_callbacks();
        setReason(reason_buf, reason_len, "hv-set-traps-failed");
        return false;
    }

    // Publish kern.hv_support = 1 so macOS Hypervisor.framework & all apps see active HV!
    __atomic_store_n(&gRegistered, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(gSyms.hv_support_available, 1, __ATOMIC_SEQ_CST);

    setReason(reason_buf, reason_len, "active");
    return true;
}

bool isRegistered() {
    return __atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE) != 0;
}

void getStats(RuntimeStats &out) {
    out.active_vms      = __atomic_load_n(&gStats.active_vms, __ATOMIC_RELAXED);
    out.active_vcpus    = __atomic_load_n(&gStats.active_vcpus, __ATOMIC_RELAXED);
    out.vmexits_total   = __atomic_load_n(&gStats.vmexits_total, __ATOMIC_RELAXED);
    out.vmexits_npf     = __atomic_load_n(&gStats.vmexits_npf, __ATOMIC_RELAXED);
    out.vmexits_io      = __atomic_load_n(&gStats.vmexits_io, __ATOMIC_RELAXED);
    out.vmexits_msr     = __atomic_load_n(&gStats.vmexits_msr, __ATOMIC_RELAXED);
    out.vmexits_cpuid   = __atomic_load_n(&gStats.vmexits_cpuid, __ATOMIC_RELAXED);
    out.vmexits_intr    = __atomic_load_n(&gStats.vmexits_intr, __ATOMIC_RELAXED);
    out.vmexits_hlt     = __atomic_load_n(&gStats.vmexits_hlt, __ATOMIC_RELAXED);
    out.vmexits_invalid = __atomic_load_n(&gStats.vmexits_invalid, __ATOMIC_RELAXED);
}

} // namespace svmrt
