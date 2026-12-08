//
// HvAbi.hpp — Exact macOS 26.7.3 (Darwin 25.6.0, xnu-12377) Hypervisor.framework
// ↔ XNU kernel trap & shared-memory ABI.
//
// Every offset and constant below is verified from disassembly of
// /System/Library/Frameworks/Hypervisor.framework/Hypervisor and
// /System/Library/Kernels/kernel (see docs/research/amd-svm-hv.md).
//
// Compiles cleanly in both kernel (-mkernel) and host unit tests.
//
#ifndef AMDZENHV_HV_ABI_HPP
#define AMDZENHV_HV_ABI_HPP

#include <stddef.h>
#include <stdint.h>

namespace hvabi {

// ===========================================================================
// Return codes (Hypervisor/hv_error.h)
// ===========================================================================
constexpr uint32_t kHvSuccess     = 0x00000000u;
constexpr uint32_t kHvError       = 0xfae94001u;
constexpr uint32_t kHvBusy        = 0xfae94002u;
constexpr uint32_t kHvBadArgument = 0xfae94003u;
constexpr uint32_t kHvNoResources = 0xfae94005u;
constexpr uint32_t kHvNoDevice    = 0xfae94006u;
constexpr uint32_t kHvDenied      = 0xfae94007u;
constexpr uint32_t kHvFault       = 0xfae94008u;
constexpr uint32_t kHvUnsupported = 0xfae9400fu;

// Memory flags (Hypervisor/hv_types.h)
constexpr uint64_t kHvMemNone  = 0ull;
constexpr uint64_t kHvMemRead  = (1ull << 0);
constexpr uint64_t kHvMemWrite = (1ull << 1);
constexpr uint64_t kHvMemExec  = (1ull << 2);

// Limits matching Hypervisor.framework (hv_capability returns 64)
constexpr uint32_t kMaxVcpus     = 64;
constexpr uint32_t kMaxSpaces    = 64;
constexpr uint32_t kFpStateSize  = 4096;  // XSAVE area bytes per vCPU
constexpr uint32_t kMsrRoStride  = 4096;  // Per-vCPU RO MSR table bytes
constexpr uint32_t kNumMsrSlots  = 144;   // 0x90 managed MSR IDs

// ===========================================================================
// XNU hv_support trap & callback interface (xnu-12377)
// ===========================================================================
enum TrapType : uint32_t {
    kTrapTask   = 0,
    kTrapThread = 1,
};

using HvTrapHandler = uint32_t (*)(void *target, uint64_t arg);

struct HvCallbacks {
    void (*dispatch)(void *vcpu);                 // +0x00
    void (*preempt)(void *vcpu);                  // +0x08
    void (*suspend)(void);                        // +0x10
    void (*thread_destroy)(void *vcpu);           // +0x18
    void (*task_destroy)(void *vm);               // +0x20
    void (*volatile_state)(void *vcpu, int flag); // +0x28
    void (*resume)(void);                         // +0x30
    void (*memory_pressure)(void);                // +0x38
};
static_assert(sizeof(HvCallbacks) == 0x40, "HvCallbacks must match XNU 64-byte layout");

// Task trap indices (0..13)
enum TaskTrapIndex : uint32_t {
    kTaskVmCreate          = 0,
    kTaskVmDestroy         = 1,
    kTaskVmSpaceCreate     = 2,
    kTaskVmSpaceDestroy    = 3,
    kTaskVmMap             = 4,
    kTaskVmUnmap           = 5,
    kTaskVmProtect         = 6,
    kTaskVmSyncTsc         = 7,
    kTaskVmAddPioNotifier  = 8,
    kTaskVmRemPioNotifier  = 9,
    kTaskVmApicOp          = 10,
    kTaskVmLapicMsi        = 11,
    kTaskVcpuCreate        = 12,
    kTaskVcpuInterrupt     = 13,
    kTaskTrapCount         = 14,
};

// Thread trap indices (0..13)
enum ThreadTrapIndex : uint32_t {
    kThreadVcpuRun              = 0,
    kThreadVcpuRunUntil         = 1,
    kThreadVcpuInvalidateTlb    = 2,
    kThreadVcpuEnableMsr        = 3,
    kThreadVcpuDisableMsr       = 4,
    kThreadVcpuDestroy          = 5,
    kThreadVcpuSetSpace         = 6,
    kThreadVcpuReadVmcs         = 7,
    kThreadVcpuSetShadowAccess  = 8,
    kThreadVcpuSetApicAddr      = 9,
    kThreadVcpuSetMsrAccess     = 10,
    kThreadVcpuReadDr           = 11,
    kThreadVcpuGetCapWriteVmcs  = 12,
    kThreadVcpuApicOp           = 13,
    kThreadTrapCount            = 14,
};

// ===========================================================================
// Userspace syscall argument structs
// ===========================================================================
struct VmCreateArgs {
    uint64_t flags;
    uint64_t info_out_uva; // points to VcpuInterfaceInfo (280 bytes)
};

struct VmMapArgs {
    uint64_t asid;
    uint64_t uva;
    uint64_t gpa;
    uint64_t size;
    uint64_t flags;
};

struct VcpuCreateArgs {
    uint64_t vcpuid_out_uva; // points to uint32_t
    uint64_t flags;
};

struct VcpuSetApicAddrArgs {
    uint64_t gpa;
    uint32_t asid;
    uint32_t reserved;
};

// ===========================================================================
// vcpu_interface_info (280 bytes, 0x118) — copied out by kTaskVmCreate
// ===========================================================================
struct VcpuInterfaceInfo {
    uint64_t fpstate_rw_offset;        // +0x000
    uint64_t fpstate_ro_offset;        // +0x008
    uint64_t fpstate_size;             // +0x010
    uint64_t msr_ro_offset;            // +0x018
    uint64_t msr_ro_stride;            // +0x020
    uint64_t cap_pinbased;             // +0x028 (cap 0)
    uint64_t cap_procbased;            // +0x030 (cap 1)
    uint64_t cap_procbased2;           // +0x038 (cap 2)
    uint64_t cap_entry;                // +0x040 (cap 3)
    uint64_t cap_exit;                 // +0x048 (cap 4)
    uint64_t cap_basic;                // +0x050 (cap 5)
    uint64_t cap_true_pinbased;        // +0x058 (cap 6)
    uint64_t cap_true_procbased;       // +0x060 (cap 7)
    uint64_t cap_true_entry;           // +0x068 (cap 8)
    uint64_t cap_true_exit;            // +0x070 (cap 9)
    uint64_t cap_misc;                 // +0x078 (cap 10)
    uint64_t cap_cr0_fixed0;           // +0x080 (cap 11)
    uint64_t cap_cr0_fixed1;           // +0x088 (cap 12)
    uint64_t cap_cr4_fixed0;           // +0x090 (cap 13)
    uint64_t cap_cr4_fixed1;           // +0x098 (cap 14)
    uint64_t cap_vmcs_enum;            // +0x0a0 (cap 15)
    uint64_t cap_ept_vpid;             // +0x0a8 (cap 16)
    uint64_t cap_preemption_timer;     // +0x0b0 (cap 32)
    uint64_t msr_info[9];              // +0x0b8..0x0f8 (hv_vmx_get_msr_info 0..8)
    uint64_t vcpu_rw_interface;        // +0x100
    uint64_t vcpu_ro_interface;        // +0x108
    uint64_t vm_commpage;              // +0x110
};
static_assert(sizeof(VcpuInterfaceInfo) == 0x118, "VcpuInterfaceInfo size mismatch");
static_assert(offsetof(VcpuInterfaceInfo, cap_pinbased) == 40, "cap_pinbased offset");
static_assert(offsetof(VcpuInterfaceInfo, cap_preemption_timer) == 176, "cap_preemption_timer offset");
static_assert(offsetof(VcpuInterfaceInfo, msr_info) == 184, "msr_info offset");
static_assert(offsetof(VcpuInterfaceInfo, vcpu_rw_interface) == 256, "vcpu_rw_interface offset");
static_assert(offsetof(VcpuInterfaceInfo, vcpu_ro_interface) == 264, "vcpu_ro_interface offset");
static_assert(offsetof(VcpuInterfaceInfo, vm_commpage) == 272, "vm_commpage offset");

// ===========================================================================
// Shared memory structures between kernel and Hypervisor.framework
// ===========================================================================

// Dirty flags at VcpuRwInterface::dirty_flags (+0x000)
constexpr uint64_t kDirtyVmcs       = (1ull << 0);  // 0x001
constexpr uint64_t kDirtyMsr        = (1ull << 2);  // 0x004
constexpr uint64_t kDirtyState      = (1ull << 3);  // 0x008
constexpr uint64_t kDirtyVmcsCtrl   = (1ull << 4);  // 0x010 (slots 1..14)
constexpr uint64_t kDirtyXcr0       = (1ull << 5);  // 0x020
constexpr uint64_t kDirtyDr         = (1ull << 6);  // 0x040
constexpr uint64_t kDirtyFp         = (1ull << 7);  // 0x080
constexpr uint64_t kDirtyTsc        = (1ull << 8);  // 0x100

// Per-vCPU RW shared state (exact stride 0xe18 bytes)
// Note: Hypervisor.framework indexes VMCS slot s at offset (0x08 + s * 8),
// so slot 0 is unused and slot s (1..91) lives at raw_slots[s] where
// offsetof(raw_slots) == 0x08.
struct __attribute__((packed)) VcpuRwInterface {
    uint64_t dirty_flags;           // +0x000
    uint64_t vmcs_slots[93];        // +0x008..+0x2ef (index = slot; slots 1..92)
    uint64_t vmcs_valid[2];         // +0x2f0..+0x2ff (128-bit bitmap)
    uint64_t vmcs_dirty[2];         // +0x300..+0x30f (128-bit bitmap)
    uint8_t  reserved_310[0x4c0];   // +0x310..+0x7cf (shadow VMCS / reserved)
    uint64_t msr_values[144];       // +0x7d0..+0xc4f (managed MSR id 0..143)
    uint64_t msr_dirty[3];          // +0xc50..+0xc67 (192-bit bitmap)
    uint64_t tsc_value;             // +0xc68
    uint64_t tsc_offset_extra;      // +0xc70
    uint64_t tsc_relative;          // +0xc78
    uint64_t regs[51];              // +0xc80..+0xe17 (hv_x86_reg_t 0..50)
};
static_assert(sizeof(VcpuRwInterface) == 0xe18, "VcpuRwInterface must be 0xe18 bytes");
static_assert(offsetof(VcpuRwInterface, vmcs_slots) == 0x008, "vmcs_slots offset");
static_assert(offsetof(VcpuRwInterface, vmcs_valid) == 0x2f0, "vmcs_valid offset");
static_assert(offsetof(VcpuRwInterface, vmcs_dirty) == 0x300, "vmcs_dirty offset");
static_assert(offsetof(VcpuRwInterface, msr_values) == 0x7d0, "msr_values offset");
static_assert(offsetof(VcpuRwInterface, msr_dirty)  == 0xc50, "msr_dirty offset");
static_assert(offsetof(VcpuRwInterface, tsc_value)  == 0xc68, "tsc_value offset");
static_assert(offsetof(VcpuRwInterface, regs)       == 0xc80, "regs offset");

// Per-vCPU RO shared state (exact stride 0x6d8 bytes)
struct __attribute__((packed)) VcpuRoInterface {
    uint64_t exec_time;             // +0x000
    uint64_t idle_time;             // +0x008
    uint64_t tsc_scale;             // +0x010 (0 = 1:1 unscaled)
    uint64_t tsc_flags;             // +0x018 (bit 1 = relative TSC mode)
    uint8_t  reserved_020[0x38];    // +0x020..+0x057
    uint8_t  msr_hw_index[144];     // +0x058..+0x0e7 (0xff = read from VcpuRwInterface::msr_values)
    uint8_t  dr_valid;              // +0x0e8 (bit 0 = DR0..DR6 valid in regs[])
    uint8_t  reserved_0e9[7];       // +0x0e9..+0x0ef
    uint8_t  cap_mask_flag;         // +0x0f0
    uint64_t vmcs_cap_mask0[93];    // +0x0f1..+0x3d8
    uint64_t vmcs_cap_mask1[93];    // +0x3d9..+0x6c0
    uint64_t vmcs_cap_valid[2];     // +0x6c1..+0x6d0
    uint8_t  reserved_6d1[7];       // +0x6d1..+0x6d7
};
static_assert(sizeof(VcpuRoInterface) == 0x6d8, "VcpuRoInterface must be 0x6d8 bytes");
static_assert(offsetof(VcpuRoInterface, msr_hw_index)   == 0x058, "msr_hw_index offset");
static_assert(offsetof(VcpuRoInterface, dr_valid)       == 0x0e8, "dr_valid offset");
static_assert(offsetof(VcpuRoInterface, cap_mask_flag)  == 0x0f0, "cap_mask_flag offset");
static_assert(offsetof(VcpuRoInterface, vmcs_cap_mask0) == 0x0f1, "vmcs_cap_mask0 offset");
static_assert(offsetof(VcpuRoInterface, vmcs_cap_mask1) == 0x3d9, "vmcs_cap_mask1 offset");
static_assert(offsetof(VcpuRoInterface, vmcs_cap_valid) == 0x6c1, "vmcs_cap_valid offset");

// VM commpage (4KB page)
struct VmCommpage {
    uint64_t tsc_base;              // +0x00
    uint64_t tsc_offset;            // +0x08
    uint32_t generation;            // +0x10 (must be non-zero)
    uint32_t reserved;              // +0x14
};

// Shared buffer sizing (all page-aligned)
constexpr size_t kPageSize         = 4096;
constexpr size_t kRwVcpuAreaBytes  = ((kMaxVcpus * sizeof(VcpuRwInterface) + kPageSize - 1) & ~(kPageSize - 1));
constexpr size_t kRwFpOffset       = kRwVcpuAreaBytes;
constexpr size_t kRwTotalBytes     = kRwFpOffset + kMaxVcpus * kFpStateSize;

constexpr size_t kRoVcpuAreaBytes  = ((kMaxVcpus * sizeof(VcpuRoInterface) + kPageSize - 1) & ~(kPageSize - 1));
constexpr size_t kRoFpOffset       = kRoVcpuAreaBytes;
constexpr size_t kRoMsrOffset      = kRoFpOffset + kMaxVcpus * kFpStateSize;
constexpr size_t kRoTotalBytes     = kRoMsrOffset + kMaxVcpus * kMsrRoStride;

// ===========================================================================
// hv_x86_reg_t indices (Hypervisor/hv_arch_x86.h)
// ===========================================================================
enum X86Reg : uint32_t {
    kRegRip = 0, kRegRflags = 1,
    kRegRax = 2, kRegRcx = 3, kRegRdx = 4, kRegRbx = 5,
    kRegRsi = 6, kRegRdi = 7, kRegRsp = 8, kRegRbp = 9,
    kRegR8  = 10, kRegR9  = 11, kRegR10 = 12, kRegR11 = 13,
    kRegR12 = 14, kRegR13 = 15, kRegR14 = 16, kRegR15 = 17,
    kRegCs = 18, kRegSs = 19, kRegDs = 20, kRegEs = 21, kRegFs = 22, kRegGs = 23,
    kRegIdtBase = 24, kRegIdtLimit = 25, kRegGdtBase = 26, kRegGdtLimit = 27,
    kRegLdtr = 28, kRegLdtBase = 29, kRegLdtLimit = 30, kRegLdtAr = 31,
    kRegTr = 32, kRegTssBase = 33, kRegTssLimit = 34, kRegTssAr = 35,
    kRegCr0 = 36, kRegCr1 = 37, kRegCr2 = 38, kRegCr3 = 39, kRegCr4 = 40,
    kRegDr0 = 41, kRegDr1 = 42, kRegDr2 = 43, kRegDr3 = 44,
    kRegDr4 = 45, kRegDr5 = 46, kRegDr6 = 47, kRegDr7 = 48,
    kRegTpr = 49, kRegXcr0 = 50,
    kRegCount = 51,
};

// ===========================================================================
// Exact Hypervisor.framework VMCS slot IDs (from vmcs_lut dump)
// Slots 1..80 are writable from userspace; 81..91 are read-only exit fields.
// ===========================================================================
enum VmcsSlot : uint32_t {
    // Control / core slots (1..14 -> sets kDirtyVmcsCtrl | kDirtyState)
    kSlotCtrlPinBased         = 1,   // 0x4000
    kSlotCtrlCpuBased         = 2,   // 0x4002
    kSlotCtrlCpuBased2        = 3,   // 0x401e
    kSlotCtrlVmEntry          = 4,   // 0x4012
    kSlotCtrlVmExit           = 5,   // 0x400c
    kSlotGuestDebugCtl        = 6,   // 0x2802
    kSlotGuestEfer            = 7,   // 0x2806
    kSlotGuestActivityState   = 8,   // 0x4826
    kSlotCtrlTscMultiplier    = 9,   // 0x2032
    kSlotCtrlCr0Mask          = 10,  // 0x6000
    kSlotGuestCr0             = 11,  // 0x6800
    kSlotCtrlCr4Mask          = 12,  // 0x6002
    kSlotGuestCr4             = 13,  // 0x6804
    kSlotCtrlExcBitmap        = 14,  // 0x4004

    // Guest selectors (15..22)
    kSlotGuestEs              = 15,  // 0x0800
    kSlotGuestCs              = 16,  // 0x0802
    kSlotGuestSs              = 17,  // 0x0804
    kSlotGuestDs              = 18,  // 0x0806
    kSlotGuestFs              = 19,  // 0x0808
    kSlotGuestGs              = 20,  // 0x080a
    kSlotGuestLdtr            = 21,  // 0x080c
    kSlotGuestTr              = 22,  // 0x080e

    // PAE PDPTEs (23..26)
    kSlotGuestPdpte0          = 23,  // 0x280a
    kSlotGuestPdpte1          = 24,  // 0x280c
    kSlotGuestPdpte2          = 25,  // 0x280e
    kSlotGuestPdpte3          = 26,  // 0x2810

    // Controls (27..35)
    kSlotCtrlPfErrMask        = 27,  // 0x4006
    kSlotCtrlPfErrMatch       = 28,  // 0x4008
    kSlotCtrlCr3Count         = 29,  // 0x400a
    kSlotCtrlVmEntryIrqInfo   = 30,  // 0x4016
    kSlotCtrlVmEntryExcErr    = 31,  // 0x4018
    kSlotCtrlVmEntryInstrLen  = 32,  // 0x401a
    kSlotCtrlTprThreshold     = 33,  // 0x401c
    kSlotCtrlPleGap           = 34,  // 0x4020
    kSlotCtrlPleWindow        = 35,  // 0x4022

    // Guest limits (36..45)
    kSlotGuestEsLimit         = 36,  // 0x4800
    kSlotGuestCsLimit         = 37,  // 0x4802
    kSlotGuestSsLimit         = 38,  // 0x4804
    kSlotGuestDsLimit         = 39,  // 0x4806
    kSlotGuestFsLimit         = 40,  // 0x4808
    kSlotGuestGsLimit         = 41,  // 0x480a
    kSlotGuestLdtrLimit       = 42,  // 0x480c
    kSlotGuestTrLimit         = 43,  // 0x480e
    kSlotGuestGdtrLimit       = 44,  // 0x4810
    kSlotGuestIdtrLimit       = 45,  // 0x4812

    // Guest Access Rights (46..53)
    kSlotGuestEsAr            = 46,  // 0x4814
    kSlotGuestCsAr            = 47,  // 0x4816
    kSlotGuestSsAr            = 48,  // 0x4818
    kSlotGuestDsAr            = 49,  // 0x481a
    kSlotGuestFsAr            = 50,  // 0x481c
    kSlotGuestGsAr            = 51,  // 0x481e
    kSlotGuestLdtrAr          = 52,  // 0x4820
    kSlotGuestTrAr            = 53,  // 0x4822

    // Guest interruptibility / sysenter / timer (54..56)
    kSlotGuestInterruptibility = 54, // 0x4824
    kSlotGuestSysenterCs      = 55,  // 0x482a
    kSlotGuestVmxTimer        = 56,  // 0x482e

    // CR0/CR4 shadows & CR3 targets (57..62)
    kSlotCtrlCr0Shadow        = 57,  // 0x6004
    kSlotCtrlCr4Shadow        = 58,  // 0x6006
    kSlotCtrlCr3Target0       = 59,  // 0x6008
    kSlotCtrlCr3Target1       = 60,  // 0x600a
    kSlotCtrlCr3Target2       = 61,  // 0x600c
    kSlotCtrlCr3Target3       = 62,  // 0x600e

    // Guest CR3 & segment bases (63..73)
    kSlotGuestCr3             = 63,  // 0x6802
    kSlotGuestEsBase          = 64,  // 0x6806
    kSlotGuestCsBase          = 65,  // 0x6808
    kSlotGuestSsBase          = 66,  // 0x680a
    kSlotGuestDsBase          = 67,  // 0x680c
    kSlotGuestFsBase          = 68,  // 0x680e
    kSlotGuestGsBase          = 69,  // 0x6810
    kSlotGuestLdtrBase        = 70,  // 0x6812
    kSlotGuestTrBase          = 71,  // 0x6814
    kSlotGuestGdtrBase        = 72,  // 0x6816
    kSlotGuestIdtrBase        = 73,  // 0x6818

    // Guest DR7, RSP, RIP, RFLAGS, pending debug, SYSENTER (74..80)
    kSlotGuestDr7             = 74,  // 0x681a
    kSlotGuestRsp             = 75,  // 0x681c
    kSlotGuestRip             = 76,  // 0x681e
    kSlotGuestRflags          = 77,  // 0x6820
    kSlotGuestDebugExc        = 78,  // 0x6822
    kSlotGuestSysenterEsp     = 79,  // 0x6824
    kSlotGuestSysenterEip     = 80,  // 0x6826

    // Read-only VM-Exit info slots (81..91)
    kSlotGuestPhysAddr        = 81,  // 0x2400 VMCS_GUEST_PHYSICAL_ADDRESS
    kSlotRoInstrError         = 82,  // 0x4400 VMCS_RO_INSTR_ERROR
    kSlotRoExitReason         = 83,  // 0x4402 VMCS_RO_EXIT_REASON
    kSlotRoVmExitIrqInfo      = 84,  // 0x4404 VMCS_RO_VMEXIT_IRQ_INFO
    kSlotRoVmExitIrqErr       = 85,  // 0x4406 VMCS_RO_VMEXIT_IRQ_ERROR
    kSlotRoIdtVectorInfo      = 86,  // 0x4408 VMCS_RO_IDT_VECTORING_INFO
    kSlotRoIdtVectorErr       = 87,  // 0x440a VMCS_RO_IDT_VECTORING_ERROR
    kSlotRoVmExitInstrLen     = 88,  // 0x440c VMCS_RO_VMEXIT_INSTR_LEN
    kSlotRoVmExitInstrInfo    = 89,  // 0x440e VMCS_RO_VMEXIT_INSTR_INFO
    kSlotRoExitQualific       = 90,  // 0x6400 VMCS_RO_EXIT_QUALIFIC
    kSlotRoGuestLinAddr       = 91,  // 0x640a VMCS_RO_GUEST_LIN_ADDR
    kSlotCtrlTscOffset        = 92,  // 0x2010 VMCS_CTRL_TSC_OFFSET
    kSlotCount                = 93,
};

// Managed MSR IDs (from msr_addr_to_id dump)
enum ManagedMsrId : uint32_t {
    kMsrIdStar          = 1,   // 0xc0000081
    kMsrIdLstar         = 2,   // 0xc0000082
    kMsrIdCstar         = 3,   // 0xc0000083
    kMsrIdFmask         = 4,   // 0xc0000084
    kMsrIdKernelGsBase  = 5,   // 0xc0000102
    kMsrIdTscAux        = 6,   // 0xc0000103
    kMsrIdSpecCtrl      = 7,   // 0x00000048
    kMsrIdXss           = 143, // 0x00000da0
    kMsrIdTsc           = 144, // 0x00000010 (handled specially)
    kMsrIdSysenterCs    = 145, // 0x00000174 (VMCS slot 55)
    kMsrIdSysenterEsp   = 146, // 0x00000175 (VMCS slot 79)
    kMsrIdSysenterEip   = 147, // 0x00000176 (VMCS slot 80)
    kMsrIdFsBase        = 148, // 0xc0000100 (VMCS slot 68)
    kMsrIdGsBase        = 149, // 0xc0000101 (VMCS slot 69)
    kMsrIdDebugCtl      = 150, // 0x000001d9 (VMCS slot 6)
};

// Helpers for slot bitmaps in VcpuRwInterface
inline void setSlotValue(VcpuRwInterface &rw, uint32_t slot, uint64_t val) {
    if (slot >= kSlotCount) return;
    rw.vmcs_slots[slot] = val;
    rw.vmcs_valid[slot >> 6] |= (1ull << (slot & 63u));
}

inline uint64_t getSlotValue(const VcpuRwInterface &rw, uint32_t slot) {
    if (slot >= kSlotCount) return 0;
    return rw.vmcs_slots[slot];
}

inline bool isSlotDirty(const VcpuRwInterface &rw, uint32_t slot) {
    if (slot >= kSlotCount) return false;
    return (rw.vmcs_dirty[slot >> 6] & (1ull << (slot & 63u))) != 0;
}

inline void clearAllDirty(VcpuRwInterface &rw) {
    rw.dirty_flags = 0;
    rw.vmcs_dirty[0] = 0;
    rw.vmcs_dirty[1] = 0;
    rw.msr_dirty[0] = 0;
    rw.msr_dirty[1] = 0;
    rw.msr_dirty[2] = 0;
}

} // namespace hvabi

#endif // AMDZENHV_HV_ABI_HPP
