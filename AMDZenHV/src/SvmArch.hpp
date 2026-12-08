//
// SvmArch.hpp — AMD-V (SVM) architectural definitions, 4KB VMCB layout,
// VM-Exit codes, intercept bits, MSRs, and NPT PTE constants.
//
// Reference: AMD64 Architecture Programmer's Manual Volume 2: System Programming,
// Chapter 15 (Secure Virtual Machine) and Appendix B (Layout of VMCB).
//
#ifndef AMDZENHV_SVM_ARCH_HPP
#define AMDZENHV_SVM_ARCH_HPP

#include <stddef.h>
#include <stdint.h>

namespace svm {

// ===========================================================================
// Architectural MSRs
// ===========================================================================
constexpr uint32_t kMsrEfer        = 0xc0000080u;
constexpr uint32_t kMsrStar        = 0xc0000081u;
constexpr uint32_t kMsrLstar       = 0xc0000082u;
constexpr uint32_t kMsrCstar       = 0xc0000083u;
constexpr uint32_t kMsrSfmask      = 0xc0000084u;
constexpr uint32_t kMsrFsBase      = 0xc0000100u;
constexpr uint32_t kMsrGsBase      = 0xc0000101u;
constexpr uint32_t kMsrKernelGsBase= 0xc0000102u;
constexpr uint32_t kMsrTscAux      = 0xc0000103u;
constexpr uint32_t kMsrVmCr        = 0xc0010114u;
constexpr uint32_t kMsrVmHsavePa   = 0xc0010117u;
constexpr uint32_t kMsrPat         = 0x00000277u;

// EFER bits
constexpr uint64_t kEferSce   = (1ull << 0);
constexpr uint64_t kEferLme   = (1ull << 8);
constexpr uint64_t kEferLma   = (1ull << 10);
constexpr uint64_t kEferNxe   = (1ull << 11);
constexpr uint64_t kEferSvme  = (1ull << 12);

// VM_CR (MSR 0xC001_0114) bits
constexpr uint64_t kVmCrLock   = (1ull << 3);
constexpr uint64_t kVmCrSvmDis = (1ull << 4);

// Default architectural PAT reset value (WB/WT/UC-/UC repeated)
constexpr uint64_t kDefaultPat = 0x0007040600070406ull;

// CPUID 0x8000000A EDX feature bits
constexpr uint32_t kSvmFeatNp           = (1u << 0);
constexpr uint32_t kSvmFeatLbrVirt      = (1u << 1);
constexpr uint32_t kSvmFeatNextRip      = (1u << 3);
constexpr uint32_t kSvmFeatFlushByAsid  = (1u << 6);
constexpr uint32_t kSvmFeatDecodeAssist = (1u << 7);
constexpr uint32_t kSvmFeatPauseFilter  = (1u << 10);
constexpr uint32_t kSvmFeatAvic         = (1u << 13);

// ===========================================================================
// VMCB Control Area Intercept Bits
// ===========================================================================
// intercept_misc1 (offset 0x00c)
constexpr uint32_t kIcptIntr       = (1u << 0);
constexpr uint32_t kIcptNmi        = (1u << 1);
constexpr uint32_t kIcptSmi        = (1u << 2);
constexpr uint32_t kIcptInit       = (1u << 3);
constexpr uint32_t kIcptVintr      = (1u << 4);
constexpr uint32_t kIcptCr0SelWr   = (1u << 5);
constexpr uint32_t kIcptIdtrRd     = (1u << 6);
constexpr uint32_t kIcptGdtrRd     = (1u << 7);
constexpr uint32_t kIcptLdtrRd     = (1u << 8);
constexpr uint32_t kIcptTrRd       = (1u << 9);
constexpr uint32_t kIcptIdtrWr     = (1u << 10);
constexpr uint32_t kIcptGdtrWr     = (1u << 11);
constexpr uint32_t kIcptLdtrWr     = (1u << 12);
constexpr uint32_t kIcptTrWr       = (1u << 13);
constexpr uint32_t kIcptRdtsc      = (1u << 14);
constexpr uint32_t kIcptRdpmc      = (1u << 15);
constexpr uint32_t kIcptCpuid      = (1u << 18);
constexpr uint32_t kIcptRsm        = (1u << 19);
constexpr uint32_t kIcptIret       = (1u << 20);
constexpr uint32_t kIcptIntn       = (1u << 21);
constexpr uint32_t kIcptInvd       = (1u << 22);
constexpr uint32_t kIcptPause      = (1u << 23);
constexpr uint32_t kIcptHlt        = (1u << 24);
constexpr uint32_t kIcptInvlpg     = (1u << 25);
constexpr uint32_t kIcptInvlpga    = (1u << 26);
constexpr uint32_t kIcptIoioProt   = (1u << 27);
constexpr uint32_t kIcptMsrProt    = (1u << 28);
constexpr uint32_t kIcptTaskSwitch = (1u << 29);
constexpr uint32_t kIcptShutdown   = (1u << 31);

// intercept_misc2 (offset 0x010)
constexpr uint32_t kIcptVmrun      = (1u << 0); // MANDATORY
constexpr uint32_t kIcptVmmcall    = (1u << 1);
constexpr uint32_t kIcptVmload     = (1u << 2);
constexpr uint32_t kIcptVmsave     = (1u << 3);
constexpr uint32_t kIcptStgi       = (1u << 4);
constexpr uint32_t kIcptClgi       = (1u << 5);
constexpr uint32_t kIcptSkinit     = (1u << 6);
constexpr uint32_t kIcptRdtscp     = (1u << 7);
constexpr uint32_t kIcptIcebp      = (1u << 8);
constexpr uint32_t kIcptWbinvd     = (1u << 9);
constexpr uint32_t kIcptMonitor    = (1u << 10);
constexpr uint32_t kIcptMwait      = (1u << 11);
constexpr uint32_t kIcptMwaitCond  = (1u << 12);
constexpr uint32_t kIcptXsetbv     = (1u << 13);

// VMCB int_ctl (offset 0x060)
constexpr uint64_t kIntCtlVIrq        = (1ull << 8);
constexpr uint64_t kIntCtlVIgnTpr     = (1ull << 20);
constexpr uint64_t kIntCtlVIntrMask   = (1ull << 24);

// VMCB nested_ctl (offset 0x090)
constexpr uint64_t kNestedCtlNpEnable = (1ull << 0);

// VMCB tlb_control (offset 0x05c)
constexpr uint8_t kTlbDoNothing       = 0;
constexpr uint8_t kTlbFlushAll        = 1;
constexpr uint8_t kTlbFlushAsid       = 3;

// VMCB Clean Bits (offset 0x0c0, AMD APM Vol 2 §15.15.3)
// 1 = field group unchanged since last VMRUN on this physical CPU; 0 = reload from VMCB.
constexpr uint32_t kCleanI            = (1u << 0);  // Intercepts, PAUSE filter, TSC_OFFSET
constexpr uint32_t kCleanIopm         = (1u << 1);  // IOPM_BASE_PA, MSRPM_BASE_PA
constexpr uint32_t kCleanAsid         = (1u << 2);  // GUEST_ASID
constexpr uint32_t kCleanTpr          = (1u << 3);  // V_TPR, V_IRQ, V_INTR_* (int_ctl)
constexpr uint32_t kCleanNp           = (1u << 4);  // NESTED_CTL, N_CR3, G_PAT
constexpr uint32_t kCleanCrx          = (1u << 5);  // CR0, CR3, CR4, EFER
constexpr uint32_t kCleanDrx          = (1u << 6);  // DR6, DR7
constexpr uint32_t kCleanDt           = (1u << 7);  // GDTR, IDTR
constexpr uint32_t kCleanSeg          = (1u << 8);  // CS, DS, ES, SS, CPL
constexpr uint32_t kCleanCr2          = (1u << 9);  // CR2
constexpr uint32_t kCleanLbr          = (1u << 10); // DBGCTL, BR_FROM/TO, LASTEXCP*
constexpr uint32_t kCleanAll          = 0x000007ffu;

// ===========================================================================
// SVM VMEXIT codes (VMCB offset 0x070)
// ===========================================================================
constexpr uint64_t kExitReadCr0       = 0x000;
constexpr uint64_t kExitReadCr15      = 0x00f;
constexpr uint64_t kExitWriteCr0      = 0x010;
constexpr uint64_t kExitWriteCr15     = 0x01f;
constexpr uint64_t kExitReadDr0       = 0x020;
constexpr uint64_t kExitReadDr15      = 0x02f;
constexpr uint64_t kExitWriteDr0      = 0x030;
constexpr uint64_t kExitWriteDr15     = 0x03f;
constexpr uint64_t kExitExcpBase      = 0x040;
constexpr uint64_t kExitExcpMax       = 0x05f;
constexpr uint64_t kExitIntr          = 0x060;
constexpr uint64_t kExitNmi           = 0x061;
constexpr uint64_t kExitSmi           = 0x062;
constexpr uint64_t kExitInit          = 0x063;
constexpr uint64_t kExitVintr         = 0x064;
constexpr uint64_t kExitCr0SelWrite   = 0x065;
constexpr uint64_t kExitIdtrRead      = 0x066;
constexpr uint64_t kExitGdtrRead      = 0x067;
constexpr uint64_t kExitLdtrRead      = 0x068;
constexpr uint64_t kExitTrRead        = 0x069;
constexpr uint64_t kExitIdtrWrite     = 0x06a;
constexpr uint64_t kExitGdtrWrite     = 0x06b;
constexpr uint64_t kExitLdtrWrite     = 0x06c;
constexpr uint64_t kExitTrWrite       = 0x06d;
constexpr uint64_t kExitRdtsc         = 0x06e;
constexpr uint64_t kExitRdpmc         = 0x06f;
constexpr uint64_t kExitCpuid         = 0x072;
constexpr uint64_t kExitRsm           = 0x073;
constexpr uint64_t kExitIret          = 0x074;
constexpr uint64_t kExitInvd          = 0x076;
constexpr uint64_t kExitPause         = 0x077;
constexpr uint64_t kExitHlt           = 0x078;
constexpr uint64_t kExitInvlpg        = 0x079;
constexpr uint64_t kExitInvlpga       = 0x07a;
constexpr uint64_t kExitIoio          = 0x07b;
constexpr uint64_t kExitMsr           = 0x07c;
constexpr uint64_t kExitTaskSwitch    = 0x07d;
constexpr uint64_t kExitShutdown      = 0x07f;
constexpr uint64_t kExitVmrun         = 0x080;
constexpr uint64_t kExitVmmcall       = 0x081;
constexpr uint64_t kExitVmload        = 0x082;
constexpr uint64_t kExitVmsave        = 0x083;
constexpr uint64_t kExitStgi          = 0x084;
constexpr uint64_t kExitClgi          = 0x085;
constexpr uint64_t kExitRdtscp        = 0x087;
constexpr uint64_t kExitWbinvd        = 0x089;
constexpr uint64_t kExitMonitor       = 0x08a;
constexpr uint64_t kExitMwait         = 0x08b;
constexpr uint64_t kExitXsetbv        = 0x08d;
constexpr uint64_t kExitNpf           = 0x400;
constexpr uint64_t kExitInvalid       = 0xffffffffffffffffull;

// ===========================================================================
// 4KB VMCB Structure (AMD APM Vol 2 Appendix B)
// ===========================================================================
struct __attribute__((packed)) VmcbSeg {
    uint16_t selector;
    uint16_t attrib;
    uint32_t limit;
    uint64_t base;
};
static_assert(sizeof(VmcbSeg) == 16, "VmcbSeg must be 16 bytes");

struct __attribute__((packed)) VmcbControlArea {
    uint16_t intercept_cr_read;      // 0x000
    uint16_t intercept_cr_write;     // 0x002
    uint16_t intercept_dr_read;      // 0x004
    uint16_t intercept_dr_write;     // 0x006
    uint32_t intercept_exceptions;   // 0x008
    uint32_t intercept_misc1;        // 0x00c
    uint32_t intercept_misc2;        // 0x010
    uint32_t intercept_misc3;        // 0x014
    uint8_t  reserved_018[0x24];     // 0x018..0x03b
    uint16_t pause_filter_thresh;    // 0x03c
    uint16_t pause_filter_count;     // 0x03e
    uint64_t iopm_base_pa;           // 0x040
    uint64_t msrpm_base_pa;          // 0x048
    uint64_t tsc_offset;             // 0x050
    uint32_t guest_asid;             // 0x058
    uint8_t  tlb_control;            // 0x05c
    uint8_t  reserved_05d[3];        // 0x05d..0x05f
    uint64_t int_ctl;                // 0x060
    uint64_t int_state;              // 0x068
    uint64_t exit_code;              // 0x070
    uint64_t exit_info1;             // 0x078
    uint64_t exit_info2;             // 0x080
    uint64_t exit_int_info;          // 0x088
    uint64_t nested_ctl;             // 0x090
    uint64_t avic_vapic_bar;         // 0x098
    uint64_t ghcb_gpa;               // 0x0a0
    uint64_t event_inj;              // 0x0a8
    uint64_t nested_cr3;             // 0x0b0
    uint64_t virt_ext;               // 0x0b8
    uint32_t clean;                  // 0x0c0
    uint32_t reserved_0c4;           // 0x0c4
    uint64_t next_rip;               // 0x0c8
    uint8_t  guest_ins_len;          // 0x0d0
    uint8_t  guest_ins[15];          // 0x0d1..0x0df
    uint64_t avic_backing_page;      // 0x0e0
    uint64_t reserved_0e8;           // 0x0e8
    uint64_t avic_logical_id;        // 0x0f0
    uint64_t avic_physical_id;       // 0x0f8
    uint8_t  reserved_100[0x300];    // 0x100..0x3ff
};
static_assert(sizeof(VmcbControlArea) == 0x400, "VmcbControlArea must be 0x400 bytes");
static_assert(offsetof(VmcbControlArea, iopm_base_pa)  == 0x040, "iopm_base_pa");
static_assert(offsetof(VmcbControlArea, guest_asid)    == 0x058, "guest_asid");
static_assert(offsetof(VmcbControlArea, exit_code)     == 0x070, "exit_code");
static_assert(offsetof(VmcbControlArea, nested_ctl)    == 0x090, "nested_ctl");
static_assert(offsetof(VmcbControlArea, event_inj)     == 0x0a8, "event_inj");
static_assert(offsetof(VmcbControlArea, nested_cr3)    == 0x0b0, "nested_cr3");
static_assert(offsetof(VmcbControlArea, next_rip)      == 0x0c8, "next_rip");

struct __attribute__((packed)) VmcbSaveArea {
    VmcbSeg  es;                     // 0x000 (VMCB 0x400)
    VmcbSeg  cs;                     // 0x010 (VMCB 0x410)
    VmcbSeg  ss;                     // 0x020 (VMCB 0x420)
    VmcbSeg  ds;                     // 0x030 (VMCB 0x430)
    VmcbSeg  fs;                     // 0x040 (VMCB 0x440)
    VmcbSeg  gs;                     // 0x050 (VMCB 0x450)
    VmcbSeg  gdtr;                   // 0x060 (VMCB 0x460)
    VmcbSeg  ldtr;                   // 0x070 (VMCB 0x470)
    VmcbSeg  idtr;                   // 0x080 (VMCB 0x480)
    VmcbSeg  tr;                     // 0x090 (VMCB 0x490)
    uint8_t  reserved_0a0[0x2b];     // 0x0a0..0x0ca
    uint8_t  cpl;                    // 0x0cb (VMCB 0x4cb)
    uint32_t reserved_0cc;           // 0x0cc..0x0cf
    uint64_t efer;                   // 0x0d0 (VMCB 0x4d0)
    uint8_t  reserved_0d8[0x70];     // 0x0d8..0x147
    uint64_t cr4;                    // 0x148 (VMCB 0x548)
    uint64_t cr3;                    // 0x150 (VMCB 0x550)
    uint64_t cr0;                    // 0x158 (VMCB 0x558)
    uint64_t dr7;                    // 0x160 (VMCB 0x560)
    uint64_t dr6;                    // 0x168 (VMCB 0x568)
    uint64_t rflags;                 // 0x170 (VMCB 0x570)
    uint64_t rip;                    // 0x178 (VMCB 0x578)
    uint8_t  reserved_180[0x58];     // 0x180..0x1d7
    uint64_t rsp;                    // 0x1d8 (VMCB 0x5d8)
    uint64_t s_cet;                  // 0x1e0 (VMCB 0x5e0)
    uint64_t ssp;                    // 0x1e8 (VMCB 0x5e8)
    uint64_t isst_addr;              // 0x1f0 (VMCB 0x5f0)
    uint64_t rax;                    // 0x1f8 (VMCB 0x5f8)
    uint64_t star;                   // 0x200 (VMCB 0x600)
    uint64_t lstar;                  // 0x208 (VMCB 0x608)
    uint64_t cstar;                  // 0x210 (VMCB 0x610)
    uint64_t sfmask;                 // 0x218 (VMCB 0x618)
    uint64_t kernel_gs_base;         // 0x220 (VMCB 0x620)
    uint64_t sysenter_cs;            // 0x228 (VMCB 0x628)
    uint64_t sysenter_esp;           // 0x230 (VMCB 0x630)
    uint64_t sysenter_eip;           // 0x238 (VMCB 0x638)
    uint64_t cr2;                    // 0x240 (VMCB 0x640)
    uint8_t  reserved_248[0x20];     // 0x248..0x267
    uint64_t g_pat;                  // 0x268 (VMCB 0x668)
    uint64_t dbgctl;                 // 0x270 (VMCB 0x670)
    uint64_t br_from;                // 0x278 (VMCB 0x678)
    uint64_t br_to;                  // 0x280 (VMCB 0x680)
    uint64_t last_excp_from;         // 0x288 (VMCB 0x688)
    uint64_t last_excp_to;           // 0x290 (VMCB 0x690)
    uint8_t  reserved_298[0x968];    // 0x298..0xbff
};
static_assert(sizeof(VmcbSaveArea) == 0xc00, "VmcbSaveArea must be 0xc00 bytes");
static_assert(offsetof(VmcbSaveArea, cpl)    == 0x0cb, "cpl");
static_assert(offsetof(VmcbSaveArea, efer)   == 0x0d0, "efer");
static_assert(offsetof(VmcbSaveArea, cr4)    == 0x148, "cr4");
static_assert(offsetof(VmcbSaveArea, rip)    == 0x178, "rip");
static_assert(offsetof(VmcbSaveArea, rsp)    == 0x1d8, "rsp");
static_assert(offsetof(VmcbSaveArea, rax)    == 0x1f8, "rax");
static_assert(offsetof(VmcbSaveArea, cr2)    == 0x240, "cr2");
static_assert(offsetof(VmcbSaveArea, g_pat)  == 0x268, "g_pat");

struct __attribute__((packed, aligned(4096))) Vmcb {
    VmcbControlArea control;
    VmcbSaveArea    save;
};
static_assert(sizeof(Vmcb) == 4096, "VMCB must be exactly 4096 bytes");

// ===========================================================================
// Guest GPR frame passed to SvmAsm.S world-switch trampoline
// ===========================================================================
struct GuestGprs {
    uint64_t rbx;   // +0x00
    uint64_t rcx;   // +0x08
    uint64_t rdx;   // +0x10
    uint64_t rsi;   // +0x18
    uint64_t rdi;   // +0x20
    uint64_t rbp;   // +0x28
    uint64_t r8;    // +0x30
    uint64_t r9;    // +0x38
    uint64_t r10;   // +0x40
    uint64_t r11;   // +0x48
    uint64_t r12;   // +0x50
    uint64_t r13;   // +0x58
    uint64_t r14;   // +0x60
    uint64_t r15;   // +0x68
};
static_assert(sizeof(GuestGprs) == 14 * 8, "GuestGprs size");

// ===========================================================================
// AMD NPT (Nested Page Table) PTE bits (standard x86-64 format)
// ===========================================================================
constexpr uint64_t kNptPresent   = (1ull << 0);
constexpr uint64_t kNptWrite     = (1ull << 1);
constexpr uint64_t kNptUser      = (1ull << 2);  // MUST be 1 on all 4 NPT levels!
constexpr uint64_t kNptAccessed  = (1ull << 5);
constexpr uint64_t kNptDirty     = (1ull << 6);
constexpr uint64_t kNptNx        = (1ull << 63);
constexpr uint64_t kNptAddrMask  = 0x000ffffffffff000ull;

// ===========================================================================
// MSR Permission Map (8KB = 4 regions x 2KB, 2 bits per MSR: bit0=RD, bit1=WR)
// ===========================================================================
constexpr size_t kIopmBytes  = 12 * 1024;
constexpr size_t kMsrpmBytes = 8 * 1024;

inline bool msrpmBitOffset(uint32_t msr, uint32_t &byte_off, uint8_t &bit_shift) {
    uint32_t region_base_byte = 0;
    uint32_t idx = 0;
    if (msr <= 0x00001fffu) {
        region_base_byte = 0x0000u;
        idx = msr;
    } else if (msr >= 0xc0000000u && msr <= 0xc0001fffu) {
        region_base_byte = 0x0800u;
        idx = msr - 0xc0000000u;
    } else if (msr >= 0xc0010000u && msr <= 0xc0011fffu) {
        region_base_byte = 0x1000u;
        idx = msr - 0xc0010000u;
    } else {
        return false;
    }
    uint32_t bit = idx * 2u;
    byte_off = region_base_byte + (bit >> 3);
    bit_shift = static_cast<uint8_t>(bit & 7u);
    return true;
}

inline void msrpmSetIntercept(uint8_t *msrpm, uint32_t msr, bool intercept_rd, bool intercept_wr) {
    uint32_t off = 0;
    uint8_t shift = 0;
    if (!msrpmBitOffset(msr, off, shift)) return;
    uint8_t mask = static_cast<uint8_t>(3u << shift);
    uint8_t val = static_cast<uint8_t>(((intercept_rd ? 1u : 0u) | (intercept_wr ? 2u : 0u)) << shift);
    msrpm[off] = static_cast<uint8_t>((msrpm[off] & ~mask) | val);
}

} // namespace svm

#endif // AMDZENHV_SVM_ARCH_HPP
