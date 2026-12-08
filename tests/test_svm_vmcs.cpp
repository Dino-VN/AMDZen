//
// test_svm_vmcs.cpp — Host unit tests for AMDZenHV Intel VMX/VMCS <-> AMD SVM/VMCB translator.
//
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "VmcsTranslator.hpp"

namespace {

uint32_t cap2ctrl(uint64_t cap, uint32_t ctrl) {
    return (ctrl | static_cast<uint32_t>(cap & 0xffffffffull)) &
           static_cast<uint32_t>(cap >> 32);
}

void testSegmentArRoundTrip() {
    // 64-bit code segment: P=1, DPL=0, S=1, Type=0xb, L=1, G=1 -> VMCS AR = 0xa09b
    uint16_t svm_cs64 = vmx::vmcsArToSvmAttr(0xa09bu);
    assert(svm_cs64 == 0x0a9bu);
    assert(vmx::svmAttrToVmcsAr(svm_cs64) == 0xa09bu);

    // 32-bit flat data segment: P=1, DPL=0, S=1, Type=0x3, D/B=1, G=1 -> VMCS AR = 0xc093
    uint16_t svm_ds32 = vmx::vmcsArToSvmAttr(0xc093u);
    assert(svm_ds32 == 0x0c93u);
    assert(vmx::svmAttrToVmcsAr(svm_ds32) == 0xc093u);

    // Real-mode code segment: 0x009b
    assert(vmx::vmcsArToSvmAttr(0x009bu) == 0x009bu);
    assert(vmx::svmAttrToVmcsAr(0x009bu) == 0x009bu);

    // Unusable segment (bit 16 set in VMCS <-> 0 in SVM)
    assert(vmx::vmcsArToSvmAttr(1u << 16) == 0);
    assert(vmx::svmAttrToVmcsAr(0) == (1u << 16));
}

void testCapabilitiesMatchQemuRequirements() {
    hvabi::VcpuInterfaceInfo info{};
    vmx::populateCapabilities(info, 0x003727ffull);

    uint32_t pin = cap2ctrl(info.cap_pinbased, vmx::kPinIntr | vmx::kPinNmi | vmx::kPinVirtualNmi);
    assert((pin & vmx::kPinIntr) != 0);
    assert((pin & vmx::kPinNmi) != 0);

    uint32_t cpu = cap2ctrl(info.cap_procbased,
                            vmx::kCpuHlt | vmx::kCpuUncondIo | vmx::kCpuMsrBitmaps |
                            vmx::kCpuIrqWnd | vmx::kCpuSecondaryCtls);
    assert((cpu & vmx::kCpuHlt) != 0);
    assert((cpu & vmx::kCpuUncondIo) != 0);
    assert((cpu & vmx::kCpuMsrBitmaps) != 0);
    assert((cpu & vmx::kCpuIrqWnd) != 0);
    assert((cpu & vmx::kCpuSecondaryCtls) != 0);

    uint32_t cpu2 = cap2ctrl(info.cap_procbased2, vmx::kCpu2Ept | vmx::kCpu2Unrestricted);
    assert((cpu2 & vmx::kCpu2Ept) != 0);
    assert((cpu2 & vmx::kCpu2Unrestricted) != 0);
}

void testInitAndSyncVmcsToVmcb() {
    hvabi::VcpuRwInterface rw{};
    hvabi::VcpuRoInterface ro{};
    svm::Vmcb vmcb{};
    svm::GuestGprs gprs{};

    vmx::initVcpuState(rw, ro, vmcb, gprs, 7, 0x100000ull, 0x104000ull, 0x200000ull);

    // Verify mandatory AMD VMCB invariants
    assert(vmcb.control.guest_asid == 7);
    assert(vmcb.control.nested_ctl == svm::kNestedCtlNpEnable);
    assert(vmcb.control.nested_cr3 == 0x200000ull);
    assert((vmcb.control.intercept_misc2 & svm::kIcptVmrun) != 0);
    assert((vmcb.save.efer & svm::kEferSvme) != 0);
    // EFER.SVME must be hidden from userspace VMCS slot!
    assert((hvabi::getSlotValue(rw, hvabi::kSlotGuestEfer) & svm::kEferSvme) == 0);
    assert(ro.msr_hw_index[hvabi::kMsrIdStar] == 0xff);
    assert(ro.dr_valid == 1);

    // Simulate userspace (QEMU) switching guest to 64-bit long mode + requesting IRQ window + event injection
    auto writeSlot = [&](uint32_t slot, uint64_t val) {
        rw.vmcs_slots[slot] = val;
        rw.vmcs_dirty[slot >> 6] |= (1ull << (slot & 63u));
        rw.vmcs_valid[slot >> 6] |= (1ull << (slot & 63u));
        rw.dirty_flags |= (slot < 15 ? (hvabi::kDirtyVmcsCtrl | hvabi::kDirtyState) : hvabi::kDirtyVmcs);
    };

    rw.regs[hvabi::kRegRax] = 0x11223344ull;
    rw.regs[hvabi::kRegRbx] = 0x55667788ull;
    writeSlot(hvabi::kSlotGuestRip, 0xffffffff80001000ull);
    writeSlot(hvabi::kSlotGuestRsp, 0xffff880000010000ull);
    writeSlot(hvabi::kSlotGuestCr0, 0x80050033ull); // PE + PG
    writeSlot(hvabi::kSlotGuestCr3, 0x0000000000102000ull);
    writeSlot(hvabi::kSlotGuestCr4, 0x000006f8ull);
    writeSlot(hvabi::kSlotGuestEfer, svm::kEferLme | svm::kEferSce | svm::kEferNxe);
    writeSlot(hvabi::kSlotCtrlVmEntry, vmx::kEntryGuestIa32e);
    writeSlot(hvabi::kSlotGuestCs, 0x0010);
    writeSlot(hvabi::kSlotGuestCsAr, 0xa09bu);
    writeSlot(hvabi::kSlotGuestSsAr, 0xc093u);
    // QEMU leaves UNCOND_IO/IO_BITMAPS/MSR_BITMAPS cleared in VMCS_CTRL_CPU_BASED
    // because AppleHV enables them unconditionally; verify SVM still keeps IOIO_PROT & MSR_PROT!
    writeSlot(hvabi::kSlotCtrlCpuBased, vmx::kCpuHlt | vmx::kCpuIrqWnd | vmx::kCpuSecondaryCtls);
    writeSlot(hvabi::kSlotCtrlVmEntryIrqInfo, vmx::kIrqValid | vmx::kIrqTypeExtInt | 0x30u);

    // Managed MSR write (LSTAR)
    rw.msr_values[hvabi::kMsrIdLstar] = 0xffffffff81000000ull;
    rw.msr_dirty[0] |= (1ull << hvabi::kMsrIdLstar);
    rw.dirty_flags |= hvabi::kDirtyMsr;

    uint64_t tsc_aux = 0;
    uint64_t xcr0 = 1;
    uint64_t cr4_shadow = 0;
    constexpr uint64_t kZen3Cr4Mask = 0x00370fffull; // Valid AMD Zen 3 CR4 bits (no bit 13 VMXE!)

    // QEMU HVF unconditionally sets Intel CR4.VMXE (bit 13 = 0x2000); verify it is stripped from VMCB
    // while preserved in shadow for VMCS readback!
    writeSlot(hvabi::kSlotGuestCr4, 0x000026f8ull);
    vmx::syncVmcsToVmcb(rw, vmcb, gprs, tsc_aux, xcr0, cr4_shadow, 0x7ull, kZen3Cr4Mask);

    assert(vmcb.save.rax == 0x11223344ull);
    assert(gprs.rbx == 0x55667788ull);
    assert(vmcb.save.rip == 0xffffffff80001000ull);
    assert(vmcb.save.cr3 == 0x00102000ull);
    assert((vmcb.save.cr4 & (1ull << 13)) == 0);        // CR4.VMXE MUST be stripped in VMCB!
    assert(vmcb.save.cr4 == 0x000006f8ull);
    assert((cr4_shadow & (1ull << 13)) != 0);           // Preserved in shadow!
    assert((vmcb.save.efer & (svm::kEferSvme | svm::kEferLme | svm::kEferLma)) ==
           (svm::kEferSvme | svm::kEferLme | svm::kEferLma));
    assert(vmcb.save.cs.attrib == 0x0a9bu);
    assert(vmcb.save.cpl == 0);
    assert((vmcb.control.intercept_misc1 & svm::kIcptVintr) != 0);
    assert((vmcb.control.intercept_misc1 & svm::kIcptIoioProt) != 0);
    assert((vmcb.control.intercept_misc1 & svm::kIcptMsrProt) != 0);
    assert((vmcb.control.int_ctl & svm::kIntCtlVIrq) != 0);
    assert(vmcb.control.event_inj == (vmx::kIrqValid | vmx::kIrqTypeExtInt | 0x30u));
    assert(vmcb.save.lstar == 0xffffffff81000000ull);
    assert(rw.dirty_flags == 0);

    // Verify sanitizeVmcb fixes illegal CR0 (CD=0, NW=1), DR6/7 upper bits, bad G_PAT
    vmcb.save.cr0 = (1ull << 29) | 0x10ull; // NW=1, CD=0
    vmcb.save.dr6 = 0xffffffffffff0ff0ull;
    vmcb.save.g_pat = 0x0202020202020202ull; // invalid PAT encoding 2
    vmx::sanitizeVmcb(vmcb, kZen3Cr4Mask);
    assert((vmcb.save.cr0 & (1ull << 29)) == 0);
    assert((vmcb.save.dr6 >> 32) == 0);
    assert(vmcb.save.g_pat == svm::kDefaultPat);

    // Regression: AMD64 SYSRET leaves VMCB.save.cpl=3 and CS=0x33 while SS.attrib.DPL may be 0.
    // Neither sanitizeVmcb() nor syncVmcsToVmcb() may clobber CPL back to 0!
    vmcb.save.cr0 = 0x80050033ull;
    vmcb.save.cr4 = 0x001506f8ull; // PAE + SMEP
    vmcb.save.efer = svm::kEferSvme | svm::kEferLme | svm::kEferLma | svm::kEferNxe;
    vmcb.save.cs = { 0x0033, 0x0afb, 0xffffffffu, 0 };
    vmcb.save.ss = { 0x002b, 0x0c93, 0xffffffffu, 0 }; // DPL=0 in attrib after AMD SYSRET!
    vmcb.save.cpl = 3;
    vmx::sanitizeVmcb(vmcb, kZen3Cr4Mask);
    assert(vmcb.save.cpl == 3);

    // Syncing back to VMCS must report SS.DPL == 3 to match CPL == 3
    vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, true, rw);
    uint64_t ss_ar = hvabi::getSlotValue(rw, hvabi::kSlotGuestSsAr);
    assert(((ss_ar >> 5) & 3u) == 3u);

    // Re-syncing dirty CS=0x33 in long mode must also derive CPL=3 even if SS.attrib has DPL=0
    vmcb.save.ss.attrib = 0x0c93;
    writeSlot(hvabi::kSlotGuestCs, 0x0033);
    rw.regs[hvabi::kRegXcr0] = 0x207ull; // x87|SSE|AVX|PKRU (Zen 3 CPUID 0xD.0)
    rw.dirty_flags |= hvabi::kDirtyXcr0;
    vmx::syncVmcsToVmcb(rw, vmcb, gprs, tsc_aux, xcr0, cr4_shadow, 0x207ull, kZen3Cr4Mask);
    assert(vmcb.save.cpl == 3);
    assert(xcr0 == 0x207ull); // PKRU bit 9 preserved!
}

void testExitTranslations() {
    hvabi::VcpuRwInterface rw{};
    svm::Vmcb vmcb{};
    svm::GuestGprs gprs{};
    vmcb.save.efer = svm::kEferSvme | svm::kEferLme | svm::kEferLma;
    vmcb.save.rip  = 0x1000;

    // 1. NPF write fault on read-only page -> EPT_VIOLATION
    vmcb.control.exit_code  = svm::kExitNpf;
    vmcb.control.exit_info1 = (1ull << 0) | (1ull << 1); // Present + Write
    vmcb.control.exit_info2 = 0xfee00020ull;             // LAPIC MMIO GPA
    uint64_t ro_pte = 0x12345000ull | svm::kNptPresent | svm::kNptUser | svm::kNptNx;
    vmx::ExitAction act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0x2000ull, ro_pte, false, rw);
    assert(act.return_to_userspace);
    assert(act.vmx_exit_reason == vmx::kReasonEptViolation);
    assert((hvabi::getSlotValue(rw, hvabi::kSlotGuestCr4) & 0x2000ull) != 0); // VMXE shadow preserved
    assert(hvabi::getSlotValue(rw, hvabi::kSlotGuestPhysAddr) == 0xfee00020ull);
    uint64_t qual = hvabi::getSlotValue(rw, hvabi::kSlotRoExitQualific);
    assert((qual & (1ull << 1)) != 0); // write access
    assert((qual & (1ull << 3)) != 0); // EPT readable
    assert((qual & (1ull << 4)) == 0); // NOT writable
    assert((qual & (1ull << 5)) == 0); // NOT executable (NX)
    assert((qual & 0x180ull) == 0x180ull); // GLA_VALID (bit 7) + XLAT_VALID (bit 8) required by QEMU HVF!
    assert(hvabi::getSlotValue(rw, hvabi::kSlotRoGuestLinAddr) == 0xfee00020ull);

    // 1b. NPF during guest page-table walk (bit 33 set) must NOT set GLA/XLAT valid
    uint64_t walk_qual = vmx::translateNpfQualification((1ull << 33) | (1ull << 0), ro_pte);
    assert((walk_qual & 0x180ull) == 0);

    // 2. IOIO 4-byte OUT to port 0x0cf8 (PCI config)
    vmcb.control.exit_code  = svm::kExitIoio;
    vmcb.control.exit_info1 = (0x0cf8ull << 16) | (1ull << 6); // OUT, SZ32, port 0xcf8
    vmcb.control.exit_info2 = 0x1002;                          // next RIP
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, false, rw);
    assert(act.return_to_userspace);
    assert(act.vmx_exit_reason == vmx::kReasonIo);
    qual = hvabi::getSlotValue(rw, hvabi::kSlotRoExitQualific);
    assert((qual & 7u) == 3u);                 // 4-byte
    assert((qual & (1ull << 3)) == 0);         // OUT
    assert(((qual >> 16) & 0xffffu) == 0x0cf8u);
    assert(hvabi::getSlotValue(rw, hvabi::kSlotRoVmExitInstrLen) == 2);

    // 3. MSR write
    vmcb.control.exit_code  = svm::kExitMsr;
    vmcb.control.exit_info1 = 1; // WRMSR
    vmcb.control.next_rip   = 0x1002;
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, false, rw);
    assert(act.vmx_exit_reason == vmx::kReasonWrmsr);
    assert(hvabi::getSlotValue(rw, hvabi::kSlotRoVmExitInstrLen) == 2);

    // 4. Host INTR without kick/AST -> stay in kernel VMRUN loop!
    vmcb.control.exit_code = svm::kExitIntr;
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, false, rw);
    assert(!act.return_to_userspace);
    assert(act.vmx_exit_reason == vmx::kReasonIrq);

    // 5. Host INTR with kick/AST -> return to userspace!
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, true, rw);
    assert(act.return_to_userspace);

    // 6. VINTR -> IRQ_WND
    vmcb.control.exit_code = svm::kExitVintr;
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, false, rw);
    assert(act.return_to_userspace);
    assert(act.vmx_exit_reason == vmx::kReasonIrqWnd);

    // 7. CR0 write from RAX (GPR 0) and CLTS (0F 06)
    vmcb.control.exit_code  = svm::kExitWriteCr0;
    vmcb.control.exit_info1 = (1ull << 63) | 0ull; // MOV CR0, RAX
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, false, rw);
    assert(act.vmx_exit_reason == vmx::kReasonMovCr);
    assert(hvabi::getSlotValue(rw, hvabi::kSlotRoExitQualific) == 0);

    vmcb.control.exit_info1 = 0; // non-MOV CR0 write
    vmcb.control.guest_ins_len = 2;
    vmcb.control.guest_ins[0] = 0x0f;
    vmcb.control.guest_ins[1] = 0x06; // CLTS
    act = vmx::syncVmcbToVmcs(vmcb, gprs, 0, 1, 0, 0, false, rw);
    assert(act.vmx_exit_reason == vmx::kReasonMovCr);
    assert(hvabi::getSlotValue(rw, hvabi::kSlotRoExitQualific) == (2ull << 4));

    // 7b. In-kernel CLTS / LMSW emulation when CR0_MASK doesn't cover modified bits
    hvabi::setSlotValue(rw, hvabi::kSlotCtrlCr0Mask, 0xc0000020ull); // PG|CD|NE (QEMU's exact mask)
    vmcb.save.cr0 = 0x8005003bull; // TS (bit 3) set
    vmcb.save.rip = 0x2000;
    vmcb.control.next_rip = 0x2002;
    assert(vmx::tryEmulateCr0WriteInKernel(vmcb, rw));
    assert((vmcb.save.cr0 & (1ull << 3)) == 0); // TS cleared!
    assert(vmcb.save.rip == 0x2002);

    // LMSW setting MP|PE without clearing PE
    vmcb.save.cr0 = 0x00000031ull; // PE=1
    vmcb.save.rip = 0x3000;
    vmcb.control.next_rip = 0x3003;
    vmcb.control.exit_info1 = 0x0002ull; // MP=1, PE=0 (PE must remain 1!)
    vmcb.control.guest_ins_len = 3;
    vmcb.control.guest_ins[0] = 0x0f;
    vmcb.control.guest_ins[1] = 0x01;
    vmcb.control.guest_ins[2] = 0xf0; // LMSW AX (/6)
    assert(vmx::tryEmulateCr0WriteInKernel(vmcb, rw));
    assert(vmcb.save.cr0 == 0x00000033ull); // PE stayed 1, MP set to 1
    assert(vmcb.save.rip == 0x3003);

    // Regular MOV CR0 must return false (handled by VMM)
    vmcb.control.exit_info1 = (1ull << 63) | 0ull;
    assert(!vmx::tryEmulateCr0WriteInKernel(vmcb, rw));

    // 8. MSRPM safety checks
    uint8_t msrpm[svm::kMsrpmBytes];
    memset(msrpm, 0xff, sizeof(msrpm));
    assert(vmx::isSafeNativeMsr(svm::kMsrLstar));
    assert(!vmx::isSafeNativeMsr(0x0000010au)); // IA32_ARCH_CAPABILITIES must stay intercepted
    svm::msrpmSetIntercept(msrpm, svm::kMsrLstar, false, false);
    uint32_t off = 0;
    uint8_t shift = 0;
    assert(svm::msrpmBitOffset(svm::kMsrLstar, off, shift));
    assert(((msrpm[off] >> shift) & 3u) == 0);

    // 9. CPUID 7.0 PKU/OSPKE masking (prevents PKU=1 without XCR0.PKRU in QEMU HVF)
    uint64_t rcx7 = 0x0040069cull; // UMIP(2)|PKU(3)|OSPKE(4)|RDPID(22)
    vmx::filterCpuidResult(7, 0, rcx7);
    assert((rcx7 & ((1ull << 3) | (1ull << 4))) == 0); // PKU & OSPKE stripped
    assert((rcx7 & (1ull << 2)) != 0);                 // UMIP preserved
    assert((rcx7 & (1ull << 22)) != 0);                // RDPID preserved
    uint64_t rcx_other = 0x00000018ull;
    vmx::filterCpuidResult(7, 1, rcx_other);
    assert(rcx_other == 0x00000018ull);                // Other subleaves untouched
    vmx::filterCpuidResult(1, 0, rcx_other);
    assert(rcx_other == 0x00000018ull);                // Other leaves untouched

    // 10. AP Wait-for-SIPI reset-vector guard
    svm::Vmcb ap{};
    ap.control.intercept_misc1 = svm::kIcptHlt;
    ap.save.cr0 = 0x20000030ull; // real mode (PE=0)
    ap.save.cs = { 0xf000, 0x009b, 0xffffu, 0xffff0000ull };
    ap.save.rip = 0xfff0ull;
    ap.control.event_inj = 0;
    assert(!vmx::shouldSynthesizeApWaitForSipi(0, ap)); // BSP (vcpu 0) MUST run 0xf000:fff0
    assert(vmx::shouldSynthesizeApWaitForSipi(1, ap));  // AP (vcpu 1) at reset vector -> HLT
    assert(vmx::shouldSynthesizeApWaitForSipi(5, ap));  // AP (vcpu 5) at reset vector -> HLT
    // Once SIPI sets CS=0x1000, base=0x10000, RIP=0x0000, AP must execute normally
    ap.save.cs.selector = 0x1000;
    ap.save.cs.base = 0x10000ull;
    ap.save.rip = 0x0ull;
    assert(!vmx::shouldSynthesizeApWaitForSipi(1, ap));

    // 11. Regression: aborting before VMRUN (kick / AST / deadline) must NOT drop EVENTINJ!
    //     It must report the pending interrupt in VMCS_RO_IDT_VECTOR_INFO so QEMU re-injects it
    //     instead of leaving the vector's APIC ISR bit permanently stuck.
    hvabi::VcpuRwInterface rw_ev{};
    svm::Vmcb vmcb_ev{};
    vmcb_ev.control.event_inj = vmx::kIrqValid | vmx::kIrqTypeExtInt | 0x31u;
    hvabi::setSlotValue(rw_ev, hvabi::kSlotCtrlVmEntryIrqInfo, vmx::kIrqValid | vmx::kIrqTypeExtInt | 0x31u);
    vmx::abortEntryBeforeVmrun(vmcb_ev, rw_ev);
    assert(vmcb_ev.control.event_inj == 0);
    assert((hvabi::getSlotValue(rw_ev, hvabi::kSlotCtrlVmEntryIrqInfo) & vmx::kIrqValid) == 0);
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoExitReason) == vmx::kReasonIrq);
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorInfo) == (vmx::kIrqValid | vmx::kIrqTypeExtInt | 0x31u));
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorErr) == 0);

    // Same for exception with error code + software interrupt instruction length
    vmcb_ev.control.event_inj = (0x00000004ull << 32) | vmx::kIrqValid | vmx::kIrqTypeHardExc | vmx::kIrqErrValid | 14u;
    vmx::abortEntryBeforeVmrun(vmcb_ev, rw_ev);
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorInfo) ==
           (vmx::kIrqValid | vmx::kIrqTypeHardExc | vmx::kIrqErrValid | 14u));
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorErr) == 4u);

    vmcb_ev.control.event_inj = vmx::kIrqValid | vmx::kIrqTypeSoftInt | 0x80u;
    hvabi::setSlotValue(rw_ev, hvabi::kSlotCtrlVmEntryInstrLen, 2u);
    vmx::abortEntryBeforeVmrun(vmcb_ev, rw_ev);
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorInfo) == (vmx::kIrqValid | vmx::kIrqTypeSoftInt | 0x80u));
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoVmExitInstrLen) == 2u);

    // Aborting with no pending event clears IDT_VECTOR_INFO cleanly
    vmx::abortEntryBeforeVmrun(vmcb_ev, rw_ev);
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorInfo) == 0);
    assert(hvabi::getSlotValue(rw_ev, hvabi::kSlotRoIdtVectorErr) == 0);

    // 12. Regression: IRQ_WND (V_IRQ + INTERCEPT_VINTR) stays armed across entries
    //     whenever VMCS_CTRL_CPU_BASED.kCpuIrqWnd remains set, even without dirtying CPU_BASED.
    hvabi::VcpuRwInterface rw_wnd{};
    hvabi::VcpuRoInterface ro_wnd{};
    svm::Vmcb vmcb_wnd{};
    svm::GuestGprs gprs_wnd{};
    vmx::initVcpuState(rw_wnd, ro_wnd, vmcb_wnd, gprs_wnd, 1, 0x1000, 0x4000, 0x8000);
    hvabi::setSlotValue(rw_wnd, hvabi::kSlotCtrlCpuBased, vmx::kCpuHlt | vmx::kCpuIrqWnd);
    hvabi::clearAllDirty(rw_wnd); // simulate VMM leaving IRQ_WND set without rewriting CPU_BASED
    vmcb_wnd.control.int_ctl = svm::kIntCtlVIntrMask;
    vmcb_wnd.control.intercept_misc1 &= ~svm::kIcptVintr;
    uint64_t tsc_aux_wnd = 0, xcr0_wnd = 1, cr4_shad_wnd = 0;
    vmx::syncVmcsToVmcb(rw_wnd, vmcb_wnd, gprs_wnd, tsc_aux_wnd, xcr0_wnd, cr4_shad_wnd, 0x7, 0xffffffffull);
    assert((vmcb_wnd.control.intercept_misc1 & svm::kIcptVintr) != 0);
    assert((vmcb_wnd.control.int_ctl & svm::kIntCtlVIrq) != 0);
    assert((vmcb_wnd.control.int_ctl & svm::kIntCtlVIgnTpr) != 0);

    // 13. VMCB clean bits: unchanged groups stay clean, modified groups get cleared
    auto dirtySlot = [](hvabi::VcpuRwInterface &rw, uint32_t slot, uint64_t val) {
        hvabi::setSlotValue(rw, slot, val);
        rw.vmcs_dirty[slot >> 6] |= (1ull << (slot & 63u));
        rw.dirty_flags |= hvabi::kDirtyVmcs;
    };
    vmcb_wnd.control.clean = svm::kCleanAll;
    hvabi::clearAllDirty(rw_wnd);
    // Touching only RAX/RIP (not clean-bit gated) preserves all clean bits
    rw_wnd.regs[hvabi::kRegRax] = 0x1234ull;
    dirtySlot(rw_wnd, hvabi::kSlotGuestRip, 0x2000ull);
    vmx::syncVmcsToVmcb(rw_wnd, vmcb_wnd, gprs_wnd, tsc_aux_wnd, xcr0_wnd, cr4_shad_wnd, 0x7, 0xffffffffull);
    assert(vmcb_wnd.control.clean == svm::kCleanAll);

    // Touching CR3 clears kCleanCrx while leaving kCleanNp/kCleanSeg/kCleanIopm/kCleanAsid clean
    dirtySlot(rw_wnd, hvabi::kSlotGuestCr3, 0x100000ull);
    vmx::syncVmcsToVmcb(rw_wnd, vmcb_wnd, gprs_wnd, tsc_aux_wnd, xcr0_wnd, cr4_shad_wnd, 0x7, 0xffffffffull);
    assert((vmcb_wnd.control.clean & svm::kCleanCrx) == 0);
    assert((vmcb_wnd.control.clean & svm::kCleanNp) != 0);
    assert((vmcb_wnd.control.clean & svm::kCleanSeg) != 0);
    assert((vmcb_wnd.control.clean & svm::kCleanAsid) != 0);

    // Clearing IRQ_WND clears kCleanI and kCleanTpr while leaving kCleanNp clean
    vmcb_wnd.control.clean = svm::kCleanAll;
    dirtySlot(rw_wnd, hvabi::kSlotCtrlCpuBased, vmx::kCpuHlt);
    vmx::syncVmcsToVmcb(rw_wnd, vmcb_wnd, gprs_wnd, tsc_aux_wnd, xcr0_wnd, cr4_shad_wnd, 0x7, 0xffffffffull);
    assert((vmcb_wnd.control.clean & svm::kCleanI) == 0);
    assert((vmcb_wnd.control.clean & svm::kCleanTpr) == 0);
    assert((vmcb_wnd.control.clean & svm::kCleanNp) != 0);
}

} // namespace

int main() {
    testSegmentArRoundTrip();
    testCapabilitiesMatchQemuRequirements();
    testInitAndSyncVmcsToVmcb();
    testExitTranslations();
    printf("test_svm_vmcs: all tests passed\n");
    return 0;
}
