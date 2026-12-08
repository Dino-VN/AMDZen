//
// VmcsTranslator.cpp — Intel VMX/VMCS ↔ AMD SVM/VMCB translation implementation.
//
#include "VmcsTranslator.hpp"

#include <string.h>

namespace vmx {

namespace {

inline uint64_t makeCapMsr(uint32_t allowed0, uint32_t allowed1) {
    return (static_cast<uint64_t>(allowed1 | allowed0) << 32) | static_cast<uint64_t>(allowed0);
}

inline uint8_t deriveCpl(const svm::VmcbSaveArea &save) {
    // In real mode (CR0.PE == 0), CPL is always 0.
    if ((save.cr0 & 1ull) == 0) return 0;
    // In virtual-8086 mode (RFLAGS.VM == 1), CPL is always 3.
    if (save.rflags & (1ull << 17)) return 3;
    // In 64-bit long mode (or when SS is unusable/null), CS.selector RPL == CPL.
    // On AMD64, SYSRET sets CPL=3 and CS.selector=0x33 (RPL=3) while leaving
    // SS.attrib.DPL=0 in the VMCB! Using SS.DPL here would clobber CPL to 0.
    if ((save.efer & svm::kEferLma) || save.ss.attrib == 0) {
        return static_cast<uint8_t>(save.cs.selector & 3u);
    }
    // In 32-bit protected mode, CPL equals SS.DPL (bits 5..6 of attrib).
    return static_cast<uint8_t>((save.ss.attrib >> 5) & 3u);
}

inline bool isPatValid(uint64_t pat) {
    for (int i = 0; i < 8; ++i) {
        uint8_t v = static_cast<uint8_t>((pat >> (i * 8)) & 0xffu);
        if (v != 0 && v != 1 && v != 4 && v != 5 && v != 6 && v != 7) return false;
    }
    return true;
}

inline bool writeVmcsSegFromRw(const hvabi::VcpuRwInterface &rw,
                               uint32_t sel_slot,
                               uint32_t lim_slot,
                               uint32_t ar_slot,
                               uint32_t base_slot,
                               svm::VmcbSeg &seg) {
    bool modified = false;
    if (hvabi::isSlotDirty(rw, sel_slot))  { seg.selector = static_cast<uint16_t>(hvabi::getSlotValue(rw, sel_slot)); modified = true; }
    if (hvabi::isSlotDirty(rw, lim_slot))  { seg.limit    = static_cast<uint32_t>(hvabi::getSlotValue(rw, lim_slot)); modified = true; }
    if (hvabi::isSlotDirty(rw, ar_slot))   { seg.attrib   = vmcsArToSvmAttr(static_cast<uint32_t>(hvabi::getSlotValue(rw, ar_slot))); modified = true; }
    if (hvabi::isSlotDirty(rw, base_slot)) { seg.base     = hvabi::getSlotValue(rw, base_slot); modified = true; }
    return modified;
}

inline void readVmcsSegToRw(const svm::VmcbSeg &seg,
                            uint32_t sel_slot,
                            uint32_t lim_slot,
                            uint32_t ar_slot,
                            uint32_t base_slot,
                            hvabi::VcpuRwInterface &rw) {
    hvabi::setSlotValue(rw, sel_slot, seg.selector);
    hvabi::setSlotValue(rw, lim_slot, seg.limit);
    hvabi::setSlotValue(rw, ar_slot, svmAttrToVmcsAr(seg.attrib));
    hvabi::setSlotValue(rw, base_slot, seg.base);
}

} // namespace

uint16_t vmcsArToSvmAttr(uint32_t vmcs_ar) {
    if (vmcs_ar & (1u << 16)) {
        return 0; // Unusable segment
    }
    return static_cast<uint16_t>((vmcs_ar & 0x00ffu) | ((vmcs_ar >> 4) & 0x0f00u));
}

uint32_t svmAttrToVmcsAr(uint16_t svm_attr) {
    if (svm_attr == 0) {
        return (1u << 16); // Unusable segment
    }
    return static_cast<uint32_t>(svm_attr & 0x00ffu) |
           (static_cast<uint32_t>(svm_attr & 0x0f00u) << 4);
}

void populateCapabilities(hvabi::VcpuInterfaceInfo &info, uint64_t host_cr4_allowed1) {
    // Pin-based: bits 1, 2, 4 are reserved-1 in legacy MSR, 0 in true MSR.
    const uint32_t pin_allowed0 = 0x00000016u;
    const uint32_t pin_allowed1 = pin_allowed0 | kPinIntr | kPinNmi | kPinVirtualNmi;

    // Primary processor-based: bits 1, 4-6, 8, 13-14, 26 reserved-1; CR3 load/store (15,16) MUST be 0 in allowed0!
    const uint32_t proc_allowed0 = 0x04006172u;
    const uint32_t proc_true_0   = 0x04006172u;
    const uint32_t proc_opt =
        kCpuIrqWnd | kCpuTscOffset | kCpuHlt | kCpuInvlpg | kCpuMwait |
        kCpuRdpmc | kCpuRdtsc | kCpuCr3Load | kCpuCr3Store |
        kCpuCr8Load | kCpuCr8Store | kCpuVirtualNmiWnd | kCpuMovDr |
        kCpuUncondIo | kCpuIoBitmaps | kCpuMsrBitmaps |
        kCpuMonitor | kCpuPause | kCpuSecondaryCtls;
    const uint32_t proc_allowed1 = proc_allowed0 | proc_opt;

    // Secondary processor-based: EPT (backed by AMD NPT) + Unrestricted Guest + RDTSCP/WBINVD/RDRAND/RDSEED/XSAVES
    const uint32_t proc2_allowed0 = 0x00000000u;
    const uint32_t proc2_allowed1 =
        kCpu2Ept | kCpu2DescTable | kCpu2Rdtscp | kCpu2Wbinvd |
        kCpu2Unrestricted | kCpu2Rdrand | kCpu2Rdseed | kCpu2Xsaves;

    // VM-Entry controls
    const uint32_t entry_allowed0 = 0x000011ffu;
    const uint32_t entry_allowed1 =
        entry_allowed0 | kEntryLoadDbg | kEntryGuestIa32e | kEntryLoadPat | kEntryLoadEfer;

    // VM-Exit controls
    const uint32_t exit_allowed0 = 0x00036dffu;
    const uint32_t exit_allowed1 =
        exit_allowed0 | kExitSaveDbg | kExitHostIa32e | kExitAckIntr |
        kExitSavePat | kExitLoadPat | kExitSaveEfer | kExitLoadEfer;

    info.cap_pinbased       = makeCapMsr(pin_allowed0, pin_allowed1);
    info.cap_procbased      = makeCapMsr(proc_allowed0, proc_allowed1);
    info.cap_procbased2     = makeCapMsr(proc2_allowed0, proc2_allowed1);
    info.cap_entry          = makeCapMsr(entry_allowed0, entry_allowed1);
    info.cap_exit           = makeCapMsr(exit_allowed0, exit_allowed1);
    info.cap_basic          = (1ull << 55) | (4096ull << 32) | 0x00000001ull; // VMX_BASIC_TRUE_CTLS
    info.cap_true_pinbased  = makeCapMsr(0x00000016u, pin_allowed1);
    info.cap_true_procbased = makeCapMsr(proc_true_0, proc_allowed1);
    info.cap_true_entry     = makeCapMsr(0x000011ffu, entry_allowed1);
    info.cap_true_exit      = makeCapMsr(0x00036dffu, exit_allowed1);
    info.cap_misc           = (1ull << 5) | (4ull << 16); // LMA store + CR3 target count 4
    // Unrestricted guest: CR0.PE and CR0.PG are NOT forced to 1.
    info.cap_cr0_fixed0     = 0x0000000000000020ull; // NE
    info.cap_cr0_fixed1     = 0x00000000ffffffffull;
    info.cap_cr4_fixed0     = 0x0000000000000000ull;
    info.cap_cr4_fixed1     = host_cr4_allowed1 ? host_cr4_allowed1 : 0x00000000003727ffull;
    info.cap_vmcs_enum      = 0x0000002aull;
    // EPT/VPID cap: 4-level walk (bit 6), WB memory (bit 14), A/D bits (bit 21)
    info.cap_ept_vpid       = (1ull << 6) | (1ull << 14) | (1ull << 21);
    info.cap_preemption_timer = 0;

    for (int i = 0; i < 9; ++i) {
        info.msr_info[i] = 0;
    }
}

void initVcpuState(hvabi::VcpuRwInterface &rw,
                   hvabi::VcpuRoInterface &ro,
                   svm::Vmcb &vmcb,
                   svm::GuestGprs &gprs,
                   uint32_t asid,
                   uint64_t iopm_pa,
                   uint64_t msrpm_pa,
                   uint64_t ncr3) {
    memset(&rw, 0, sizeof(rw));
    memset(&ro, 0, sizeof(ro));
    memset(&vmcb, 0, sizeof(vmcb));
    memset(&gprs, 0, sizeof(gprs));

    // All managed MSRs are read/written from VcpuRwInterface::msr_values (0xff sentinel)
    memset(ro.msr_hw_index, 0xff, sizeof(ro.msr_hw_index));
    ro.dr_valid = 1;

    // Allow arbitrary scalar writes in vmcs_cap_mask0/1 for all slots
    for (uint32_t s = 0; s < hvabi::kSlotCount; ++s) {
        ro.vmcs_cap_mask0[s] = 0ull;
        ro.vmcs_cap_mask1[s] = ~0ull;
    }
    ro.vmcs_cap_valid[0] = ~0ull;
    ro.vmcs_cap_valid[1] = ~0ull;

    // VMCB mandatory control area setup
    vmcb.control.intercept_misc1 =
        svm::kIcptIntr | svm::kIcptNmi | svm::kIcptCpuid |
        svm::kIcptHlt | svm::kIcptIoioProt | svm::kIcptMsrProt |
        svm::kIcptShutdown | svm::kIcptInvd;
    vmcb.control.intercept_misc2 =
        svm::kIcptVmrun | svm::kIcptVmmcall | svm::kIcptVmload |
        svm::kIcptVmsave | svm::kIcptStgi | svm::kIcptClgi |
        svm::kIcptSkinit | svm::kIcptXsetbv;
    vmcb.control.iopm_base_pa  = iopm_pa;
    vmcb.control.msrpm_base_pa = msrpm_pa;
    vmcb.control.guest_asid    = asid ? asid : 1u;
    vmcb.control.tlb_control   = svm::kTlbFlushAll;
    vmcb.control.int_ctl       = svm::kIntCtlVIntrMask;
    vmcb.control.nested_ctl    = svm::kNestedCtlNpEnable;
    vmcb.control.nested_cr3    = ncr3;

    // Default x86 real-mode reset state
    vmcb.save.cs = { 0xf000, 0x009b, 0x0000ffffu, 0xffff0000ull };
    vmcb.save.ds = { 0x0000, 0x0093, 0x0000ffffu, 0x00000000ull };
    vmcb.save.es = vmcb.save.ds;
    vmcb.save.ss = vmcb.save.ds;
    vmcb.save.fs = vmcb.save.ds;
    vmcb.save.gs = vmcb.save.ds;
    vmcb.save.gdtr = { 0, 0, 0x0000ffffu, 0 };
    vmcb.save.idtr = { 0, 0, 0x0000ffffu, 0 };
    vmcb.save.ldtr = { 0, 0x0082, 0x0000ffffu, 0 };
    vmcb.save.tr   = { 0, 0x008b, 0x0000ffffu, 0 };
    vmcb.save.cpl    = 0;
    vmcb.save.efer   = svm::kEferSvme;
    vmcb.save.cr0    = 0x0000000060000010ull;
    vmcb.save.cr4    = 0;
    vmcb.save.cr3    = 0;
    vmcb.save.dr6    = 0xffff0ff0ull;
    vmcb.save.dr7    = 0x00000400ull;
    vmcb.save.rflags = 0x0000000000000002ull;
    vmcb.save.rip    = 0x000000000000fff0ull;
    vmcb.save.g_pat  = svm::kDefaultPat;

    // Mirror reset state into VcpuRwInterface so userspace reads see valid initial values
    rw.regs[hvabi::kRegXcr0] = 1ull; // x87 always set
    rw.regs[hvabi::kRegDr6]  = vmcb.save.dr6;
    syncVmcbToVmcs(vmcb, gprs, 0, 1ull, 0, 0, false, rw);
    hvabi::setSlotValue(rw, hvabi::kSlotRoExitReason, 0);
    hvabi::clearAllDirty(rw);
}

void sanitizeVmcb(svm::Vmcb &vmcb, uint64_t host_cr4_valid_mask) {
    // AMD APM Vol 2 §15.5.1 Canonicalization and Consistency Checks:
    // 1. CR0: clear reserved bits, fix illegal (CD=0 && NW=1) and (PG=1 && PE=0).
    constexpr uint64_t kValidCr0Mask = 0x00000000e005003full; // PG|CD|NW|AM|WP|NE|ET|TS|EM|MP|PE
    uint64_t cr0 = vmcb.save.cr0 & kValidCr0Mask;
    if ((cr0 & (1ull << 29)) && !(cr0 & (1ull << 30))) {
        cr0 &= ~(1ull << 29); // NW=1 with CD=0 is illegal
    }
    if ((cr0 & (1ull << 31)) && !(cr0 & 1ull)) {
        cr0 &= ~(1ull << 31); // PG=1 with PE=0 is illegal
    }
    vmcb.save.cr0 = cr0;

    // 2. CR4: strip Intel-only VMXE (bit 13) / SMXE (bit 14) and any unsupported bits!
    //    QEMU HVF unconditionally sets CR4.VMXE (0x2000), which is reserved (MBZ) on AMD
    //    and triggers immediate VMEXIT_INVALID (-1) if left in VMCB.
    const uint64_t amd_cr4_mask = (host_cr4_valid_mask ? host_cr4_valid_mask : 0x00000000000007ffull) &
                                  ~((1ull << 13) | (1ull << 14));
    uint64_t cr4 = vmcb.save.cr4 & amd_cr4_mask;
    vmcb.save.cr4 = cr4;

    // 3. EFER: EFER.SVME (bit 12) MUST be 1; strip reserved bits; keep LMA consistent.
    constexpr uint64_t kValidEferMask = 0x000000000000fd01ull;
    uint64_t efer = (vmcb.save.efer & kValidEferMask) | svm::kEferSvme;
    const bool pg  = (cr0 & (1ull << 31)) != 0;
    const bool pe  = (cr0 & 1ull) != 0;
    const bool pae = (cr4 & (1ull << 5)) != 0;
    if (pg && pe && pae && (efer & svm::kEferLme)) {
        efer |= svm::kEferLma;
        // CS.L=1 and CS.D=1 simultaneously in long mode is illegal
        if ((vmcb.save.cs.attrib & (1u << 9)) && (vmcb.save.cs.attrib & (1u << 10))) {
            vmcb.save.cs.attrib &= static_cast<uint16_t>(~(1u << 10));
        }
    } else {
        efer &= ~svm::kEferLma;
        if (pg && (efer & svm::kEferLme) && !pae) {
            // LME=1 & PG=1 without PAE=1 is illegal on AMD
            efer &= ~svm::kEferLme;
        }
    }
    vmcb.save.efer = efer;

    // 4. DR6/DR7 upper 32 bits MUST be zero on AMD SVM.
    vmcb.save.dr6 &= 0xffffffffull;
    vmcb.save.dr7 &= 0xffffffffull;

    // 5. CR3 reserved upper bits (above 48-bit PA) must be 0 when paging is enabled.
    if (pg) {
        vmcb.save.cr3 &= 0x0000ffffffffffffull;
    }

    // 6. Enforce AMD APM §15.5.1 CPL invariants WITHOUT clobbering hardware-maintained
    //    CPL in protected/long mode (after AMD SYSRET, VMCB.save.cpl == 3 and CS.RPL == 3
    //    even if SS.attrib.DPL == 0; overwriting cpl from SS.attrib would drop Ring-3
    //    usermode into Ring 0 and trigger SMEP #PF!).
    if ((cr0 & 1ull) == 0) {
        vmcb.save.cpl = 0;
    } else if (vmcb.save.rflags & (1ull << 17)) {
        vmcb.save.cpl = 3;
    } else {
        vmcb.save.cpl &= 3u;
    }

    // 7. G_PAT must have valid memory-type encodings in all 8 bytes when NPT is enabled.
    if (!isPatValid(vmcb.save.g_pat)) {
        vmcb.save.g_pat = svm::kDefaultPat;
    }

    // 8. Mandatory control invariants: INTERCEPT_VMRUN, ASID >= 1, NPT enabled, valid EVENTINJ.
    vmcb.control.intercept_misc2 |= svm::kIcptVmrun;
    if (vmcb.control.guest_asid == 0) vmcb.control.guest_asid = 1;
    vmcb.control.nested_ctl |= svm::kNestedCtlNpEnable;

    if (vmcb.control.event_inj & kIrqValid) {
        uint32_t ev = static_cast<uint32_t>(vmcb.control.event_inj & 0xffffffffull);
        uint32_t type = ev & kIrqTypeMask;
        uint32_t vec  = ev & 0xffu;
        if (type == kIrqTypeNmi) {
            ev = (ev & ~0x8ffu) | 2u; // NMI must be vector 2 with EV=0
        } else if (type == kIrqTypeExtInt || type == kIrqTypeSoftInt) {
            ev &= ~kIrqErrValid;      // EV must be 0 for INTR/SOFTINT
        } else if (type == kIrqTypeHardExc) {
            if (vec > 31) ev = 0;     // Invalid exception vector
        } else {
            ev = 0;                   // Illegal event type
        }
        vmcb.control.event_inj = ev ? ((vmcb.control.event_inj & 0xffffffff00000000ull) | ev) : 0ull;
    }
}

void syncVmcsToVmcb(hvabi::VcpuRwInterface &rw,
                    svm::Vmcb &vmcb,
                    svm::GuestGprs &gprs,
                    uint64_t &guest_tsc_aux,
                    uint64_t &guest_xcr0,
                    uint64_t &guest_cr4_shadow,
                    uint64_t host_xcr0_mask,
                    uint64_t host_cr4_valid_mask) {
    uint32_t dirty_clean = 0;

    // Always sync GPRs from VcpuRwInterface::regs[] (direct registers have no dirty bit)
    vmcb.save.rax = rw.regs[hvabi::kRegRax];
    gprs.rbx = rw.regs[hvabi::kRegRbx];
    gprs.rcx = rw.regs[hvabi::kRegRcx];
    gprs.rdx = rw.regs[hvabi::kRegRdx];
    gprs.rsi = rw.regs[hvabi::kRegRsi];
    gprs.rdi = rw.regs[hvabi::kRegRdi];
    gprs.rbp = rw.regs[hvabi::kRegRbp];
    gprs.r8  = rw.regs[hvabi::kRegR8];
    gprs.r9  = rw.regs[hvabi::kRegR9];
    gprs.r10 = rw.regs[hvabi::kRegR10];
    gprs.r11 = rw.regs[hvabi::kRegR11];
    gprs.r12 = rw.regs[hvabi::kRegR12];
    gprs.r13 = rw.regs[hvabi::kRegR13];
    gprs.r14 = rw.regs[hvabi::kRegR14];
    gprs.r15 = rw.regs[hvabi::kRegR15];
    if (vmcb.save.cr2 != rw.regs[hvabi::kRegCr2]) {
        vmcb.save.cr2 = rw.regs[hvabi::kRegCr2];
        dirty_clean |= svm::kCleanCr2;
    }

    if (rw.dirty_flags & hvabi::kDirtyXcr0) {
        uint64_t desired = rw.regs[hvabi::kRegXcr0] | 1ull;
        if (host_xcr0_mask != 0) {
            desired &= host_xcr0_mask;
        }
        if ((desired & (1ull << 2)) && !(desired & (1ull << 1))) {
            desired |= (1ull << 1); // AVX requires SSE
        }
        guest_xcr0 = desired | 1ull;
    }

    if (rw.dirty_flags & hvabi::kDirtyDr) {
        vmcb.save.dr6 = rw.regs[hvabi::kRegDr6];
        dirty_clean |= svm::kCleanDrx;
    }

    // Check VMCS slots if dirty
    if (rw.dirty_flags & (hvabi::kDirtyVmcs | hvabi::kDirtyVmcsCtrl | hvabi::kDirtyState)) {
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestRip))    vmcb.save.rip    = hvabi::getSlotValue(rw, hvabi::kSlotGuestRip);
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestRsp))    vmcb.save.rsp    = hvabi::getSlotValue(rw, hvabi::kSlotGuestRsp);
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestRflags)) vmcb.save.rflags = hvabi::getSlotValue(rw, hvabi::kSlotGuestRflags) | 2ull;
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestCr0))    { vmcb.save.cr0 = hvabi::getSlotValue(rw, hvabi::kSlotGuestCr0); dirty_clean |= svm::kCleanCrx; }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestCr3))    { vmcb.save.cr3 = hvabi::getSlotValue(rw, hvabi::kSlotGuestCr3); dirty_clean |= svm::kCleanCrx; }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestCr4)) {
            uint64_t raw_cr4 = hvabi::getSlotValue(rw, hvabi::kSlotGuestCr4);
            guest_cr4_shadow = raw_cr4;
            vmcb.save.cr4 = raw_cr4;
            dirty_clean |= svm::kCleanCrx;
        }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestDr7))      { vmcb.save.dr7    = hvabi::getSlotValue(rw, hvabi::kSlotGuestDr7);      dirty_clean |= svm::kCleanDrx; }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestDebugCtl)) { vmcb.save.dbgctl = hvabi::getSlotValue(rw, hvabi::kSlotGuestDebugCtl); dirty_clean |= svm::kCleanLbr; }

        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestSysenterCs))  vmcb.save.sysenter_cs  = hvabi::getSlotValue(rw, hvabi::kSlotGuestSysenterCs);
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestSysenterEsp)) vmcb.save.sysenter_esp = hvabi::getSlotValue(rw, hvabi::kSlotGuestSysenterEsp);
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestSysenterEip)) vmcb.save.sysenter_eip = hvabi::getSlotValue(rw, hvabi::kSlotGuestSysenterEip);

        // EFER: preserve mandatory EFER.SVME bit 12 and keep LMA consistent with CR0.PG & EFER.LME
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestEfer) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlVmEntry) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotGuestCr0)) {
            uint64_t efer = hvabi::getSlotValue(rw, hvabi::kSlotGuestEfer);
            uint64_t vmentry = hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntry);
            if (vmentry & kEntryGuestIa32e) {
                efer |= (svm::kEferLme | svm::kEferLma);
            }
            if ((vmcb.save.cr0 & (1ull << 31)) && (efer & svm::kEferLme)) {
                efer |= svm::kEferLma;
            } else if ((vmcb.save.cr0 & (1ull << 31)) == 0) {
                efer &= ~svm::kEferLma;
            }
            vmcb.save.efer = efer | svm::kEferSvme;
            dirty_clean |= svm::kCleanCrx;
        }

        // Segments (ES/CS/SS/DS + CPL belong to kCleanSeg; FS/GS/LDTR/TR are loaded by VMLOAD)
        if (writeVmcsSegFromRw(rw, hvabi::kSlotGuestEs, hvabi::kSlotGuestEsLimit, hvabi::kSlotGuestEsAr, hvabi::kSlotGuestEsBase, vmcb.save.es)) dirty_clean |= svm::kCleanSeg;
        if (writeVmcsSegFromRw(rw, hvabi::kSlotGuestCs, hvabi::kSlotGuestCsLimit, hvabi::kSlotGuestCsAr, hvabi::kSlotGuestCsBase, vmcb.save.cs)) dirty_clean |= svm::kCleanSeg;
        if (writeVmcsSegFromRw(rw, hvabi::kSlotGuestSs, hvabi::kSlotGuestSsLimit, hvabi::kSlotGuestSsAr, hvabi::kSlotGuestSsBase, vmcb.save.ss)) dirty_clean |= svm::kCleanSeg;
        if (writeVmcsSegFromRw(rw, hvabi::kSlotGuestDs, hvabi::kSlotGuestDsLimit, hvabi::kSlotGuestDsAr, hvabi::kSlotGuestDsBase, vmcb.save.ds)) dirty_clean |= svm::kCleanSeg;
        writeVmcsSegFromRw(rw, hvabi::kSlotGuestFs, hvabi::kSlotGuestFsLimit, hvabi::kSlotGuestFsAr, hvabi::kSlotGuestFsBase, vmcb.save.fs);
        writeVmcsSegFromRw(rw, hvabi::kSlotGuestGs, hvabi::kSlotGuestGsLimit, hvabi::kSlotGuestGsAr, hvabi::kSlotGuestGsBase, vmcb.save.gs);
        writeVmcsSegFromRw(rw, hvabi::kSlotGuestLdtr, hvabi::kSlotGuestLdtrLimit, hvabi::kSlotGuestLdtrAr, hvabi::kSlotGuestLdtrBase, vmcb.save.ldtr);
        writeVmcsSegFromRw(rw, hvabi::kSlotGuestTr, hvabi::kSlotGuestTrLimit, hvabi::kSlotGuestTrAr, hvabi::kSlotGuestTrBase, vmcb.save.tr);

        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestGdtrBase))  { vmcb.save.gdtr.base  = hvabi::getSlotValue(rw, hvabi::kSlotGuestGdtrBase);                       dirty_clean |= svm::kCleanDt; }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestGdtrLimit)) { vmcb.save.gdtr.limit = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotGuestGdtrLimit)); dirty_clean |= svm::kCleanDt; }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestIdtrBase))  { vmcb.save.idtr.base  = hvabi::getSlotValue(rw, hvabi::kSlotGuestIdtrBase);                       dirty_clean |= svm::kCleanDt; }
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestIdtrLimit)) { vmcb.save.idtr.limit = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotGuestIdtrLimit)); dirty_clean |= svm::kCleanDt; }

        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestCs) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotGuestSs) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotGuestSsAr) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotGuestCr0) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotGuestRflags)) {
            vmcb.save.cpl = deriveCpl(vmcb.save);
            dirty_clean |= svm::kCleanSeg;
        }

        // Interruptibility state (STI / MOV-SS shadow)
        if (hvabi::isSlotDirty(rw, hvabi::kSlotGuestInterruptibility)) {
            uint64_t intr = hvabi::getSlotValue(rw, hvabi::kSlotGuestInterruptibility);
            vmcb.control.int_state = (intr & (kIntrStiBlocking | kIntrMovssBlocking)) ? 1ull : 0ull;
        }

        // Exception bitmap
        if (hvabi::isSlotDirty(rw, hvabi::kSlotCtrlExcBitmap)) {
            vmcb.control.intercept_exceptions = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotCtrlExcBitmap));
            dirty_clean |= svm::kCleanI;
        }

        // Execution controls -> SVM intercept masks
        if (hvabi::isSlotDirty(rw, hvabi::kSlotCtrlPinBased) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlCpuBased) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlCpuBased2) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlCr0Mask) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlCr4Mask)) {
            const uint32_t cpu  = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotCtrlCpuBased));
            const uint32_t cpu2 = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotCtrlCpuBased2));

            // Apple Hypervisor.framework (AppleHV) ALWAYS enables I/O port and MSR
            // interception in kernel regardless of userspace's CPU_BASED bits (QEMU
            // leaves bits 24/25/28 cleared in VMCS_CTRL_CPU_BASED). Always keep
            // IOIO_PROT and MSR_PROT set so guest I/O and MSRs trap to the VMM!
            uint32_t m1 = svm::kIcptIntr | svm::kIcptNmi | svm::kIcptCpuid |
                          svm::kIcptIoioProt | svm::kIcptMsrProt |
                          svm::kIcptShutdown | svm::kIcptInvd;
            uint32_t m2 = svm::kIcptVmrun | svm::kIcptVmmcall | svm::kIcptVmload |
                          svm::kIcptVmsave | svm::kIcptStgi | svm::kIcptClgi |
                          svm::kIcptSkinit | svm::kIcptXsetbv;

            if (cpu & kCpuHlt)                                  m1 |= svm::kIcptHlt;
            if (cpu & kCpuInvlpg)                               m1 |= svm::kIcptInvlpg;
            if (cpu & kCpuRdpmc)                                m1 |= svm::kIcptRdpmc;
            if (cpu & kCpuRdtsc)                                m1 |= svm::kIcptRdtsc;
            if (cpu & kCpuPause)                                m1 |= svm::kIcptPause;
            if (cpu & kCpuMonitor)                              m2 |= svm::kIcptMonitor;
            if (cpu & kCpuMwait)                                m2 |= svm::kIcptMwait;
            if (cpu2 & kCpu2Wbinvd)                             m2 |= svm::kIcptWbinvd;
            if (cpu2 & kCpu2DescTable) {
                m1 |= svm::kIcptGdtrRd | svm::kIcptIdtrRd | svm::kIcptLdtrRd | svm::kIcptTrRd |
                      svm::kIcptGdtrWr | svm::kIcptIdtrWr | svm::kIcptLdtrWr | svm::kIcptTrWr;
            }

            // Interrupt window request (CPU_BASED_IRQ_WND -> V_IRQ + INTERCEPT_VINTR)
            const uint64_t new_int_ctl = (cpu & kCpuIrqWnd)
                ? (svm::kIntCtlVIntrMask | svm::kIntCtlVIrq | svm::kIntCtlVIgnTpr)
                : svm::kIntCtlVIntrMask;
            if (cpu & kCpuIrqWnd) {
                m1 |= svm::kIcptVintr;
            }
            if (vmcb.control.int_ctl != new_int_ctl) {
                vmcb.control.int_ctl = new_int_ctl;
                dirty_clean |= svm::kCleanTpr;
            }

            // CR intercepts
            uint16_t cr_rd = 0;
            uint16_t cr_wr = 0;
            if (cpu & kCpuCr3Load)  cr_wr |= (1u << 3);
            if (cpu & kCpuCr3Store) cr_rd |= (1u << 3);
            if (cpu & kCpuCr8Load)  cr_wr |= (1u << 8);
            if (cpu & kCpuCr8Store) cr_rd |= (1u << 8);
            // If host requested CR0/CR4 write trapping via guest/host masks, intercept CR0/CR4 writes
            if (hvabi::getSlotValue(rw, hvabi::kSlotCtrlCr0Mask) != 0) {
                cr_wr |= (1u << 0);
            }
            if (hvabi::getSlotValue(rw, hvabi::kSlotCtrlCr4Mask) != 0) {
                cr_wr |= (1u << 4);
            }
            vmcb.control.intercept_cr_read  = cr_rd;
            vmcb.control.intercept_cr_write = cr_wr;

            // DR intercepts
            if (cpu & kCpuMovDr) {
                vmcb.control.intercept_dr_read  = 0x00ffu;
                vmcb.control.intercept_dr_write = 0x00ffu;
            } else {
                vmcb.control.intercept_dr_read  = 0;
                vmcb.control.intercept_dr_write = 0;
            }

            vmcb.control.intercept_misc1 = m1;
            vmcb.control.intercept_misc2 = m2;
            dirty_clean |= svm::kCleanI;
        }

        // TSC offset
        if (hvabi::isSlotDirty(rw, hvabi::kSlotCtrlTscOffset)) {
            vmcb.control.tsc_offset = hvabi::getSlotValue(rw, hvabi::kSlotCtrlTscOffset);
            dirty_clean |= svm::kCleanI;
        }

        // Event injection (VMCS_CTRL_VMENTRY_IRQ_INFO -> VMCB EVENTINJ)
        if (hvabi::isSlotDirty(rw, hvabi::kSlotCtrlVmEntryIrqInfo) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlVmEntryExcErr) ||
            hvabi::isSlotDirty(rw, hvabi::kSlotCtrlVmEntryInstrLen)) {
            uint32_t irq_info = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntryIrqInfo));
            if (irq_info & kIrqValid) {
                uint32_t err = static_cast<uint32_t>(hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntryExcErr));
                uint32_t type = irq_info & kIrqTypeMask;
                // Map Intel privileged/software exception types (5, 6) to AMD software interrupt (4)
                if (type == (5u << kIrqTypeShift) || type == (6u << kIrqTypeShift)) {
                    irq_info = (irq_info & ~kIrqTypeMask) | kIrqTypeSoftInt;
                }
                vmcb.control.event_inj = (static_cast<uint64_t>(err) << 32) | static_cast<uint64_t>(irq_info);
                if ((irq_info & kIrqTypeMask) == kIrqTypeSoftInt) {
                    uint64_t ilen = hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntryInstrLen);
                    vmcb.control.next_rip = vmcb.save.rip + ilen;
                }
            } else {
                vmcb.control.event_inj = 0;
            }
        }
    }

    // Always keep SVM V_IRQ / INTERCEPT_VINTR synchronized with VMCS_CTRL_CPU_BASED.IRQ_WND
    // (Intel VMX preserves IRQ_WND across exits unless userspace explicitly clears it).
    {
        const uint32_t prev_m1 = vmcb.control.intercept_misc1;
        const uint64_t prev_ic = vmcb.control.int_ctl;
        if (hvabi::getSlotValue(rw, hvabi::kSlotCtrlCpuBased) & kCpuIrqWnd) {
            vmcb.control.intercept_misc1 |= svm::kIcptVintr;
            vmcb.control.int_ctl = svm::kIntCtlVIntrMask | svm::kIntCtlVIrq | svm::kIntCtlVIgnTpr;
        } else {
            vmcb.control.intercept_misc1 &= ~svm::kIcptVintr;
            vmcb.control.int_ctl = svm::kIntCtlVIntrMask;
        }
        if (vmcb.control.intercept_misc1 != prev_m1) dirty_clean |= svm::kCleanI;
        if (vmcb.control.int_ctl != prev_ic)         dirty_clean |= svm::kCleanTpr;
    }

    // Managed MSRs
    if (rw.dirty_flags & hvabi::kDirtyMsr) {
        if (rw.msr_dirty[0] & (1ull << hvabi::kMsrIdStar))         vmcb.save.star           = rw.msr_values[hvabi::kMsrIdStar];
        if (rw.msr_dirty[0] & (1ull << hvabi::kMsrIdLstar))        vmcb.save.lstar          = rw.msr_values[hvabi::kMsrIdLstar];
        if (rw.msr_dirty[0] & (1ull << hvabi::kMsrIdCstar))        vmcb.save.cstar          = rw.msr_values[hvabi::kMsrIdCstar];
        if (rw.msr_dirty[0] & (1ull << hvabi::kMsrIdFmask))        vmcb.save.sfmask         = rw.msr_values[hvabi::kMsrIdFmask];
        if (rw.msr_dirty[0] & (1ull << hvabi::kMsrIdKernelGsBase)) vmcb.save.kernel_gs_base = rw.msr_values[hvabi::kMsrIdKernelGsBase];
        if (rw.msr_dirty[0] & (1ull << hvabi::kMsrIdTscAux))       guest_tsc_aux            = rw.msr_values[hvabi::kMsrIdTscAux];
    }

    // Relative TSC write from hv_vcpu_set_tsc_relative / hv_vcpu_write_msr(TSC)
    if (rw.dirty_flags & hvabi::kDirtyTsc) {
        vmcb.control.tsc_offset = rw.tsc_relative;
        dirty_clean |= svm::kCleanI;
    }

    // Enforce AMD APM §15.5.1 invariants (and mark any mutated clean group dirty)
    const uint64_t s_cr0   = vmcb.save.cr0;
    const uint64_t s_cr3   = vmcb.save.cr3;
    const uint64_t s_cr4   = vmcb.save.cr4;
    const uint64_t s_efer  = vmcb.save.efer;
    const uint64_t s_dr6   = vmcb.save.dr6;
    const uint64_t s_dr7   = vmcb.save.dr7;
    const uint8_t  s_cpl   = vmcb.save.cpl;
    const uint64_t s_gpat  = vmcb.save.g_pat;
    const uint32_t s_icpt2 = vmcb.control.intercept_misc2;
    const uint32_t s_asid  = vmcb.control.guest_asid;
    const uint64_t s_nctl  = vmcb.control.nested_ctl;

    sanitizeVmcb(vmcb, host_cr4_valid_mask);

    if (vmcb.save.cr0 != s_cr0 || vmcb.save.cr3 != s_cr3 ||
        vmcb.save.cr4 != s_cr4 || vmcb.save.efer != s_efer)         dirty_clean |= svm::kCleanCrx;
    if (vmcb.save.dr6 != s_dr6 || vmcb.save.dr7 != s_dr7)           dirty_clean |= svm::kCleanDrx;
    if (vmcb.save.cpl != s_cpl)                                     dirty_clean |= svm::kCleanSeg;
    if (vmcb.save.g_pat != s_gpat || vmcb.control.nested_ctl != s_nctl) dirty_clean |= svm::kCleanNp;
    if (vmcb.control.intercept_misc2 != s_icpt2)                    dirty_clean |= svm::kCleanI;
    if (vmcb.control.guest_asid != s_asid)                          dirty_clean |= svm::kCleanAsid;

    // Preserve AMD APM §15.15.3 clean bits for unchanged VMCB groups
    vmcb.control.clean &= ~dirty_clean;
    hvabi::clearAllDirty(rw);
}

uint64_t translateIoioQualification(uint64_t info1) {
    // AMD SVM IOIO EXITINFO1:
    //   bit 0:     TYPE (1 = IN, 0 = OUT)
    //   bit 2:     STR  (1 = INS/OUTS string)
    //   bit 3:     REP  (1 = REP prefix)
    //   bit 4:     SZ8  (1 = 1-byte)
    //   bit 5:     SZ16 (1 = 2-byte)
    //   bit 6:     SZ32 (1 = 4-byte)
    //   bits 31:16 PORT
    // Intel VMX IO Exit Qualification:
    //   bits 2:0:  Size (0=1B, 1=2B, 3=4B)
    //   bit 3:     Direction (0=OUT, 1=IN)
    //   bit 4:     String (1=INS/OUTS)
    //   bit 5:     REP (1=REP)
    //   bit 6:     Operand encoding (0=DX, 1=imm)
    //   bits 31:16 Port
    uint64_t size_bits = 0;
    if (info1 & (1ull << 6))      size_bits = 3; // 4-byte
    else if (info1 & (1ull << 5)) size_bits = 1; // 2-byte
    else                          size_bits = 0; // 1-byte

    uint64_t qual = size_bits;
    if (info1 & (1ull << 0)) qual |= (1ull << 3); // IN
    if (info1 & (1ull << 2)) qual |= (1ull << 4); // String
    if (info1 & (1ull << 3)) qual |= (1ull << 5); // REP
    qual |= (info1 & 0xffff0000ull);              // Port in bits 31:16
    return qual;
}

uint64_t translateNpfQualification(uint64_t info1, uint64_t npt_pte) {
    // AMD SVM NPF EXITINFO1 (error code):
    //   bit 0: P (0 = not present, 1 = protection violation)
    //   bit 1: W (1 = write access, 0 = read access)
    //   bit 2: U (user access)
    //   bit 4: I/D (1 = instruction fetch)
    //   bit 32: fault during final guest physical address translation
    //   bit 33: fault during guest page-table walk
    // Intel EPT Violation Qualification:
    //   bit 0: data read
    //   bit 1: data write
    //   bit 2: instruction fetch
    //   bit 3: EPT readable
    //   bit 4: EPT writable
    //   bit 5: EPT executable
    //   bit 7: guest linear address valid
    //   bit 8: final translation (vs guest page-table walk)
    uint64_t qual = 0;
    const bool is_write = (info1 & (1ull << 1)) != 0;
    const bool is_fetch = (info1 & (1ull << 4)) != 0;
    if (is_fetch)      qual |= (1ull << 2);
    else if (is_write) qual |= (1ull << 1);
    else               qual |= (1ull << 0);

    if (npt_pte & svm::kNptPresent) {
        qual |= (1ull << 3); // readable
        if (npt_pte & svm::kNptWrite)         qual |= (1ull << 4); // writable
        if ((npt_pte & svm::kNptNx) == 0)     qual |= (1ull << 5); // executable
    }

    if ((info1 & (1ull << 33)) == 0) {
        // Final guest-physical translation fault (not a guest page-table walk fault).
        // Intel VMX sets both bit 7 (EPT_VIOLATION_GLA_VALID) and bit 8
        // (EPT_VIOLATION_XLAT_VALID); QEMU HVF's ept_emulation_fault() explicitly
        // requires (qual & 0x180) == 0x180 before emulating MMIO!
        qual |= (1ull << 7) | (1ull << 8);
    }
    return qual;
}

bool tryEmulateCr0WriteInKernel(svm::Vmcb &vmcb, const hvabi::VcpuRwInterface &rw) {
    if (vmcb.control.exit_code != svm::kExitWriteCr0) return false;
    // Bit 63 (MOV_CR_VALID) set => regular MOV CR0, rGP; let VMM handle masked writes.
    if (vmcb.control.exit_info1 & (1ull << 63)) return false;

    const uint8_t *ins = vmcb.control.guest_ins;
    const uint8_t len  = vmcb.control.guest_ins_len;
    if (!ins || len < 2) return false;

    uint8_t idx = 0;
    while (idx < len && (ins[idx] == 0x66 || ins[idx] == 0x67 ||
                         (ins[idx] >= 0x40 && ins[idx] <= 0x4f))) {
        idx++;
    }

    const uint64_t cr0_mask = hvabi::getSlotValue(rw, hvabi::kSlotCtrlCr0Mask);
    const uint64_t old_cr0  = vmcb.save.cr0;
    uint64_t new_cr0 = old_cr0;
    uint64_t fallback_len = 0;

    if (idx + 1 < len && ins[idx] == 0x0f && ins[idx + 1] == 0x06) {
        // CLTS: clear CR0.TS (bit 3)
        if (cr0_mask & (1ull << 3)) return false;
        new_cr0 = old_cr0 & ~(1ull << 3);
        fallback_len = static_cast<uint64_t>(idx) + 2ull;
    } else if (idx + 2 < len && ins[idx] == 0x0f && ins[idx + 1] == 0x01 &&
               ((ins[idx + 2] >> 3) & 7u) == 6u) {
        // LMSW: update CR0[3:0] (PE, MP, EM, TS), never clearing PE once set
        const uint64_t src = vmcb.control.exit_info1 & 0xfull;
        new_cr0 = (old_cr0 & ~0xfull) | src | (old_cr0 & 1ull);
        if ((new_cr0 ^ old_cr0) & cr0_mask) return false;
        fallback_len = len;
    } else {
        return false;
    }

    vmcb.save.cr0 = new_cr0;
    if (vmcb.control.next_rip > vmcb.save.rip && (vmcb.control.next_rip - vmcb.save.rip) <= 15) {
        vmcb.save.rip = vmcb.control.next_rip;
    } else {
        vmcb.save.rip += fallback_len;
    }
    vmcb.control.clean &= ~svm::kCleanCrx;
    return true;
}

void filterCpuidResult(uint32_t leaf, uint32_t subleaf, uint64_t &rcx) {
    if (leaf == 7u && subleaf == 0u) {
        // Strip PKU (bit 3) and OSPKE (bit 4) so guests never see PKU=1 without
        // XCR0.PKRU (bit 9) when a VMM (like Google Android Emulator HVF) hardcodes
        // CPUID 0xD.0 EAX &= 0x7 while passing through host CPUID 7.0 ECX.
        rcx &= ~((1ull << 3) | (1ull << 4));
    }
}

bool shouldSynthesizeApWaitForSipi(uint32_t vcpu_id, const svm::Vmcb &vmcb) {
    return vcpu_id != 0 &&
           (vmcb.control.intercept_misc1 & svm::kIcptHlt) != 0 &&
           (vmcb.save.cr0 & 1ull) == 0 &&
           vmcb.save.cs.selector == 0xf000u &&
           vmcb.save.cs.base == 0xffff0000ull &&
           vmcb.save.rip == 0xfff0ull &&
           (vmcb.control.event_inj & kIrqValid) == 0;
}

void abortEntryBeforeVmrun(svm::Vmcb &vmcb, hvabi::VcpuRwInterface &rw) {
    const uint64_t pending_ev = vmcb.control.event_inj;
    vmcb.control.event_inj = 0;

    // Clear VMENTRY_IRQ_INFO valid bit (matching Intel VMX VM-exit semantics)
    const uint64_t entry_irq = hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntryIrqInfo);
    hvabi::setSlotValue(rw, hvabi::kSlotCtrlVmEntryIrqInfo,
                        entry_irq & ~static_cast<uint64_t>(kIrqValid));

    uint64_t instr_len = 0;
    if (pending_ev & kIrqValid) {
        const uint32_t ev_lo = static_cast<uint32_t>(pending_ev & 0xffffffffull);
        hvabi::setSlotValue(rw, hvabi::kSlotRoIdtVectorInfo, ev_lo);
        hvabi::setSlotValue(rw, hvabi::kSlotRoIdtVectorErr, (pending_ev >> 32) & 0xffffffffull);
        if ((ev_lo & kIrqTypeMask) == kIrqTypeSoftInt) {
            instr_len = hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntryInstrLen);
        }
    } else {
        hvabi::setSlotValue(rw, hvabi::kSlotRoIdtVectorInfo, 0);
        hvabi::setSlotValue(rw, hvabi::kSlotRoIdtVectorErr, 0);
    }

    hvabi::setSlotValue(rw, hvabi::kSlotRoExitReason, kReasonIrq);
    hvabi::setSlotValue(rw, hvabi::kSlotRoExitQualific, 0);
    hvabi::setSlotValue(rw, hvabi::kSlotRoVmExitInstrLen, instr_len);
    hvabi::setSlotValue(rw, hvabi::kSlotRoVmExitInstrInfo, 0);
}

uint64_t translateCrQualification(uint64_t exit_code, uint64_t info1,
                                  const uint8_t guest_ins[15], uint8_t guest_ins_len) {
    // AMD SVM:
    //   exit_code 0x00..0x0f = READ CRn  (Intel access_type = 1: MOV from CR)
    //   exit_code 0x10..0x1f = WRITE CRn (Intel access_type = 0: MOV to CR)
    //   With DecodeAssists, info1[3:0] = GPR number, info1[63] = valid (1 = MOV CRx, 0 = LMSW/CLTS/SMSW)
    const bool is_write = (exit_code >= svm::kExitWriteCr0 && exit_code <= svm::kExitWriteCr15);
    const uint64_t cr_num = is_write ? (exit_code - svm::kExitWriteCr0) : (exit_code - svm::kExitReadCr0);

    // Detect CLTS (0F 06) and LMSW (0F 01 /6) when MOV_CR_VALID (bit 63) is clear on CR0 write
    if (is_write && cr_num == 0 && (info1 & (1ull << 63)) == 0 && guest_ins && guest_ins_len >= 2) {
        uint8_t idx = 0;
        while (idx < guest_ins_len && (guest_ins[idx] == 0x66 || guest_ins[idx] == 0x67 ||
                                       (guest_ins[idx] >= 0x40 && guest_ins[idx] <= 0x4f))) {
            idx++;
        }
        if (idx + 1 < guest_ins_len && guest_ins[idx] == 0x0f && guest_ins[idx + 1] == 0x06) {
            return (2ull << 4); // Intel CLTS (access_type = 2)
        }
        if (idx + 2 < guest_ins_len && guest_ins[idx] == 0x0f && guest_ins[idx + 1] == 0x01 &&
            ((guest_ins[idx + 2] >> 3) & 7u) == 6u) {
            return (3ull << 4) | ((info1 & 0xffffull) << 16); // Intel LMSW (access_type = 3)
        }
    }

    const uint64_t access_type = is_write ? 0ull : 1ull;
    const uint64_t gpr = info1 & 0xfull;

    // Intel MOV CR qualification: bits 3:0 = CR#, bits 5:4 = access type, bits 11:8 = GPR
    return (cr_num & 0xfull) | (access_type << 4) | (gpr << 8);
}

ExitAction syncVmcbToVmcs(const svm::Vmcb &vmcb,
                          const svm::GuestGprs &gprs,
                          uint64_t guest_tsc_aux,
                          uint64_t guest_xcr0,
                          uint64_t guest_cr4_shadow,
                          uint64_t npt_pte,
                          bool kick_or_ast_pending,
                          hvabi::VcpuRwInterface &rw) {
    // Copy GPRs back
    rw.regs[hvabi::kRegRax] = vmcb.save.rax;
    rw.regs[hvabi::kRegRbx] = gprs.rbx;
    rw.regs[hvabi::kRegRcx] = gprs.rcx;
    rw.regs[hvabi::kRegRdx] = gprs.rdx;
    rw.regs[hvabi::kRegRsi] = gprs.rsi;
    rw.regs[hvabi::kRegRdi] = gprs.rdi;
    rw.regs[hvabi::kRegRbp] = gprs.rbp;
    rw.regs[hvabi::kRegR8]  = gprs.r8;
    rw.regs[hvabi::kRegR9]  = gprs.r9;
    rw.regs[hvabi::kRegR10] = gprs.r10;
    rw.regs[hvabi::kRegR11] = gprs.r11;
    rw.regs[hvabi::kRegR12] = gprs.r12;
    rw.regs[hvabi::kRegR13] = gprs.r13;
    rw.regs[hvabi::kRegR14] = gprs.r14;
    rw.regs[hvabi::kRegR15] = gprs.r15;
    rw.regs[hvabi::kRegCr2] = vmcb.save.cr2;
    rw.regs[hvabi::kRegDr6] = vmcb.save.dr6;
    rw.regs[hvabi::kRegXcr0] = guest_xcr0;

    // Copy core architectural state into VMCS slots
    hvabi::setSlotValue(rw, hvabi::kSlotGuestRip, vmcb.save.rip);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestRsp, vmcb.save.rsp);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestRflags, vmcb.save.rflags);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestCr0, vmcb.save.cr0);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestCr3, vmcb.save.cr3);
    // Preserve Intel CR4.VMXE shadow bit if userspace set it
    hvabi::setSlotValue(rw, hvabi::kSlotGuestCr4, vmcb.save.cr4 | (guest_cr4_shadow & (1ull << 13)));
    hvabi::setSlotValue(rw, hvabi::kSlotGuestDr7, vmcb.save.dr7);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestDebugCtl, vmcb.save.dbgctl);
    // Hide EFER.SVME from guest/VMM!
    hvabi::setSlotValue(rw, hvabi::kSlotGuestEfer, vmcb.save.efer & ~svm::kEferSvme);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestSysenterCs, vmcb.save.sysenter_cs);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestSysenterEsp, vmcb.save.sysenter_esp);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestSysenterEip, vmcb.save.sysenter_eip);

    // Mirror VMENTRY_GUEST_IA32E if EFER.LMA is set
    uint64_t vmentry = hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntry);
    if (vmcb.save.efer & svm::kEferLma) vmentry |= kEntryGuestIa32e;
    else                               vmentry &= ~kEntryGuestIa32e;
    hvabi::setSlotValue(rw, hvabi::kSlotCtrlVmEntry, vmentry);

    // Segments (mirror hardware CPL into VMCS SS.DPL in protected/long mode so VMM
    // sees Intel-VMX-consistent SS.DPL == CPL even after AMD SYSRET).
    readVmcsSegToRw(vmcb.save.es, hvabi::kSlotGuestEs, hvabi::kSlotGuestEsLimit, hvabi::kSlotGuestEsAr, hvabi::kSlotGuestEsBase, rw);
    readVmcsSegToRw(vmcb.save.cs, hvabi::kSlotGuestCs, hvabi::kSlotGuestCsLimit, hvabi::kSlotGuestCsAr, hvabi::kSlotGuestCsBase, rw);
    svm::VmcbSeg ss_out = vmcb.save.ss;
    if ((vmcb.save.cr0 & 1ull) && ss_out.attrib != 0) {
        ss_out.attrib = static_cast<uint16_t>((ss_out.attrib & ~(3u << 5)) | ((vmcb.save.cpl & 3u) << 5));
    }
    readVmcsSegToRw(ss_out, hvabi::kSlotGuestSs, hvabi::kSlotGuestSsLimit, hvabi::kSlotGuestSsAr, hvabi::kSlotGuestSsBase, rw);
    readVmcsSegToRw(vmcb.save.ds, hvabi::kSlotGuestDs, hvabi::kSlotGuestDsLimit, hvabi::kSlotGuestDsAr, hvabi::kSlotGuestDsBase, rw);
    readVmcsSegToRw(vmcb.save.fs, hvabi::kSlotGuestFs, hvabi::kSlotGuestFsLimit, hvabi::kSlotGuestFsAr, hvabi::kSlotGuestFsBase, rw);
    readVmcsSegToRw(vmcb.save.gs, hvabi::kSlotGuestGs, hvabi::kSlotGuestGsLimit, hvabi::kSlotGuestGsAr, hvabi::kSlotGuestGsBase, rw);
    readVmcsSegToRw(vmcb.save.ldtr, hvabi::kSlotGuestLdtr, hvabi::kSlotGuestLdtrLimit, hvabi::kSlotGuestLdtrAr, hvabi::kSlotGuestLdtrBase, rw);
    readVmcsSegToRw(vmcb.save.tr, hvabi::kSlotGuestTr, hvabi::kSlotGuestTrLimit, hvabi::kSlotGuestTrAr, hvabi::kSlotGuestTrBase, rw);

    hvabi::setSlotValue(rw, hvabi::kSlotGuestGdtrBase, vmcb.save.gdtr.base);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestGdtrLimit, vmcb.save.gdtr.limit);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestIdtrBase, vmcb.save.idtr.base);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestIdtrLimit, vmcb.save.idtr.limit);

    // Interruptibility state
    hvabi::setSlotValue(rw, hvabi::kSlotGuestInterruptibility, (vmcb.control.int_state & 1ull) ? kIntrStiBlocking : 0ull);

    // Managed MSRs saved by VMSAVE
    rw.msr_values[hvabi::kMsrIdStar]         = vmcb.save.star;
    rw.msr_values[hvabi::kMsrIdLstar]        = vmcb.save.lstar;
    rw.msr_values[hvabi::kMsrIdCstar]        = vmcb.save.cstar;
    rw.msr_values[hvabi::kMsrIdFmask]        = vmcb.save.sfmask;
    rw.msr_values[hvabi::kMsrIdKernelGsBase] = vmcb.save.kernel_gs_base;
    rw.msr_values[hvabi::kMsrIdTscAux]       = guest_tsc_aux;

    // Clear VMENTRY_IRQ_INFO valid bit (consumed by hardware)
    uint64_t entry_irq = hvabi::getSlotValue(rw, hvabi::kSlotCtrlVmEntryIrqInfo);
    hvabi::setSlotValue(rw, hvabi::kSlotCtrlVmEntryIrqInfo, entry_irq & ~static_cast<uint64_t>(kIrqValid));

    // IDT-Vectoring info (EXITINTINFO)
    const uint64_t exit_int = vmcb.control.exit_int_info;
    hvabi::setSlotValue(rw, hvabi::kSlotRoIdtVectorInfo, exit_int & 0xffffffffull);
    hvabi::setSlotValue(rw, hvabi::kSlotRoIdtVectorErr, (exit_int >> 32) & 0xffffffffull);

    // Compute default instruction length from next_rip (NRIPS supported on Zen)
    uint64_t instr_len = 0;
    if (vmcb.control.next_rip > vmcb.save.rip && (vmcb.control.next_rip - vmcb.save.rip) <= 15) {
        instr_len = vmcb.control.next_rip - vmcb.save.rip;
    }

    uint32_t reason = kReasonEntryFailGuest;
    uint64_t qual = 0;
    uint64_t gpa = 0;
    uint64_t gla = 0;
    uint64_t vmexit_irq_info = 0;
    uint64_t vmexit_irq_err  = 0;
    bool return_user = true;

    const uint64_t code  = vmcb.control.exit_code;
    const uint64_t info1 = vmcb.control.exit_info1;
    const uint64_t info2 = vmcb.control.exit_info2;

    if (code == svm::kExitIntr || code == svm::kExitNmi) {
        reason = kReasonIrq;
        // Never re-enter silently if an injected event was interrupted (EXITINTINFO valid)
        return_user = kick_or_ast_pending || ((exit_int & kIrqValid) != 0);
    } else if (code == svm::kExitVintr) {
        reason = kReasonIrqWnd;
    } else if (code == svm::kExitCpuid) {
        reason = kReasonCpuid;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitHlt) {
        reason = kReasonHlt;
        if (instr_len == 0) instr_len = 1;
    } else if (code == svm::kExitIoio) {
        reason = kReasonIo;
        qual = translateIoioQualification(info1);
        if (info2 > vmcb.save.rip && (info2 - vmcb.save.rip) <= 15) {
            instr_len = info2 - vmcb.save.rip;
        }
    } else if (code == svm::kExitMsr) {
        reason = (info1 & 1ull) ? kReasonWrmsr : kReasonRdmsr;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitNpf) {
        reason = kReasonEptViolation;
        gpa = info2;
        qual = translateNpfQualification(info1, npt_pte);
        if (qual & (1ull << 7)) {
            gla = info2;
        }
    } else if (code == svm::kExitShutdown) {
        reason = kReasonTripleFault;
    } else if (code == svm::kExitXsetbv) {
        reason = kReasonXsetbv;
        if (instr_len == 0) instr_len = 3;
    } else if (code == svm::kExitPause) {
        reason = kReasonPause;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitInvlpg) {
        reason = kReasonInvlpg;
        qual = info1;
    } else if (code == svm::kExitInvd) {
        reason = kReasonInvd;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitWbinvd) {
        reason = kReasonWbinvd;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitRdtsc) {
        reason = kReasonRdtsc;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitRdtscp) {
        reason = kReasonRdtscp;
        if (instr_len == 0) instr_len = 3;
    } else if (code == svm::kExitRdpmc) {
        reason = kReasonRdpmc;
        if (instr_len == 0) instr_len = 2;
    } else if (code == svm::kExitMonitor) {
        reason = kReasonMonitor;
        if (instr_len == 0) instr_len = 3;
    } else if (code == svm::kExitMwait) {
        reason = kReasonMwait;
        if (instr_len == 0) instr_len = 3;
    } else if (code == svm::kExitVmmcall) {
        reason = kReasonVmcall;
        if (instr_len == 0) instr_len = 3;
    } else if (code == svm::kExitTaskSwitch) {
        reason = kReasonTask;
        qual = info1;
    } else if (code <= svm::kExitWriteCr15) {
        reason = kReasonMovCr;
        qual = translateCrQualification(code, info1, vmcb.control.guest_ins, vmcb.control.guest_ins_len);
    } else if (code >= svm::kExitReadDr0 && code <= svm::kExitWriteDr15) {
        reason = kReasonMovDr;
        bool is_wr = (code >= svm::kExitWriteDr0);
        uint64_t dr = is_wr ? (code - svm::kExitWriteDr0) : (code - svm::kExitReadDr0);
        uint64_t gpr = info1 & 0xfull;
        qual = (dr & 7ull) | (is_wr ? 0ull : (1ull << 4)) | (gpr << 8);
    } else if (code >= svm::kExitExcpBase && code <= svm::kExitExcpMax) {
        reason = kReasonExcNmi;
        uint32_t vec = static_cast<uint32_t>(code - svm::kExitExcpBase);
        bool has_err = (vec == 8 || (vec >= 10 && vec <= 14) || vec == 17 || vec == 21);
        vmexit_irq_info = kIrqValid | kIrqTypeHardExc | vec | (has_err ? kIrqErrValid : 0u);
        vmexit_irq_err  = has_err ? (info1 & 0xffffffffull) : 0ull;
        if (vec == 14) {
            qual = info2; // #PF faulting linear address
            gla  = info2;
        }
    } else if (code >= svm::kExitIdtrRead && code <= svm::kExitTrWrite) {
        if (code == svm::kExitIdtrRead || code == svm::kExitGdtrRead ||
            code == svm::kExitIdtrWrite || code == svm::kExitGdtrWrite) {
            reason = kReasonGdtrIdtr;
        } else {
            reason = kReasonLdtrTr;
        }
    } else if (code == svm::kExitInvalid) {
        reason = kReasonEntryFailGuest | (1u << 31); // VM-entry failure bit 31
    }

    hvabi::setSlotValue(rw, hvabi::kSlotRoExitReason, reason);
    hvabi::setSlotValue(rw, hvabi::kSlotRoExitQualific, qual);
    hvabi::setSlotValue(rw, hvabi::kSlotRoVmExitInstrLen, instr_len);
    hvabi::setSlotValue(rw, hvabi::kSlotRoVmExitInstrInfo, 0);
    hvabi::setSlotValue(rw, hvabi::kSlotRoVmExitIrqInfo, vmexit_irq_info);
    hvabi::setSlotValue(rw, hvabi::kSlotRoVmExitIrqErr, vmexit_irq_err);
    hvabi::setSlotValue(rw, hvabi::kSlotGuestPhysAddr, gpa);
    hvabi::setSlotValue(rw, hvabi::kSlotRoGuestLinAddr, gla);

    return ExitAction{ return_user, reason };
}

uint32_t managedMsrIdToAddr(uint32_t id) {
    switch (id) {
    case hvabi::kMsrIdStar:         return svm::kMsrStar;
    case hvabi::kMsrIdLstar:        return svm::kMsrLstar;
    case hvabi::kMsrIdCstar:        return svm::kMsrCstar;
    case hvabi::kMsrIdFmask:        return svm::kMsrSfmask;
    case hvabi::kMsrIdKernelGsBase: return svm::kMsrKernelGsBase;
    case hvabi::kMsrIdTscAux:       return svm::kMsrTscAux;
    case hvabi::kMsrIdSpecCtrl:     return 0x00000048u;
    case hvabi::kMsrIdXss:          return 0x00000da0u;
    case hvabi::kMsrIdTsc:          return 0x00000010u;
    case hvabi::kMsrIdSysenterCs:   return 0x00000174u;
    case hvabi::kMsrIdSysenterEsp:  return 0x00000175u;
    case hvabi::kMsrIdSysenterEip:  return 0x00000176u;
    case hvabi::kMsrIdFsBase:       return svm::kMsrFsBase;
    case hvabi::kMsrIdGsBase:       return svm::kMsrGsBase;
    case hvabi::kMsrIdDebugCtl:     return 0x000001d9u;
    default:                        return 0;
    }
}

bool isSafeNativeMsr(uint32_t msr_addr) {
    // Only allow direct native guest access to MSRs that VMLOAD/VMSAVE or our
    // VMRUN wrapper explicitly saves and restores between host and guest!
    switch (msr_addr) {
    case 0x00000010u:          // IA32_TSC (offset by VMCB tsc_offset; RDTSC safe, WRMSR still trapped)
    case 0x00000174u:          // IA32_SYSENTER_CS
    case 0x00000175u:          // IA32_SYSENTER_ESP
    case 0x00000176u:          // IA32_SYSENTER_EIP
    case svm::kMsrStar:
    case svm::kMsrLstar:
    case svm::kMsrCstar:
    case svm::kMsrSfmask:
    case svm::kMsrFsBase:
    case svm::kMsrGsBase:
    case svm::kMsrKernelGsBase:
    case svm::kMsrTscAux:
        return true;
    default:
        return false;
    }
}

} // namespace vmx
