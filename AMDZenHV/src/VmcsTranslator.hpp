//
// VmcsTranslator.hpp — Pure, host-testable Intel VMX/VMCS ↔ AMD SVM/VMCB
// translation engine.
//
// Translates Hypervisor.framework's Intel VMCS shared-memory representation
// (HvAbi.hpp) to/from AMD-V 4KB VMCB state (SvmArch.hpp).
//
#ifndef AMDZENHV_VMCS_TRANSLATOR_HPP
#define AMDZENHV_VMCS_TRANSLATOR_HPP

#include <stdint.h>

#include "HvAbi.hpp"
#include "SvmArch.hpp"

namespace vmx {

// Intel VMX control bits (Hypervisor/hv_arch_vmx.h)
constexpr uint32_t kPinIntr              = (1u << 0);
constexpr uint32_t kPinNmi               = (1u << 3);
constexpr uint32_t kPinVirtualNmi        = (1u << 5);

constexpr uint32_t kCpuIrqWnd            = (1u << 2);
constexpr uint32_t kCpuTscOffset         = (1u << 3);
constexpr uint32_t kCpuHlt               = (1u << 7);
constexpr uint32_t kCpuInvlpg            = (1u << 9);
constexpr uint32_t kCpuMwait             = (1u << 10);
constexpr uint32_t kCpuRdpmc             = (1u << 11);
constexpr uint32_t kCpuRdtsc             = (1u << 12);
constexpr uint32_t kCpuCr3Load           = (1u << 15);
constexpr uint32_t kCpuCr3Store          = (1u << 16);
constexpr uint32_t kCpuCr8Load           = (1u << 19);
constexpr uint32_t kCpuCr8Store          = (1u << 20);
constexpr uint32_t kCpuVirtualNmiWnd     = (1u << 22);
constexpr uint32_t kCpuMovDr             = (1u << 23);
constexpr uint32_t kCpuUncondIo          = (1u << 24);
constexpr uint32_t kCpuIoBitmaps         = (1u << 25);
constexpr uint32_t kCpuMsrBitmaps        = (1u << 28);
constexpr uint32_t kCpuMonitor           = (1u << 29);
constexpr uint32_t kCpuPause             = (1u << 30);
constexpr uint32_t kCpuSecondaryCtls     = (1u << 31);

constexpr uint32_t kCpu2Ept              = (1u << 1);
constexpr uint32_t kCpu2DescTable        = (1u << 2);
constexpr uint32_t kCpu2Rdtscp           = (1u << 3);
constexpr uint32_t kCpu2Wbinvd           = (1u << 6);
constexpr uint32_t kCpu2Unrestricted     = (1u << 7);
constexpr uint32_t kCpu2Rdrand           = (1u << 11);
constexpr uint32_t kCpu2Rdseed           = (1u << 16);
constexpr uint32_t kCpu2Xsaves           = (1u << 20);

constexpr uint32_t kExitSaveDbg          = (1u << 2);
constexpr uint32_t kExitHostIa32e        = (1u << 9);
constexpr uint32_t kExitAckIntr          = (1u << 15);
constexpr uint32_t kExitSavePat          = (1u << 18);
constexpr uint32_t kExitLoadPat          = (1u << 19);
constexpr uint32_t kExitSaveEfer         = (1u << 20);
constexpr uint32_t kExitLoadEfer         = (1u << 21);

constexpr uint32_t kEntryLoadDbg         = (1u << 2);
constexpr uint32_t kEntryGuestIa32e      = (1u << 9);
constexpr uint32_t kEntryLoadPat         = (1u << 14);
constexpr uint32_t kEntryLoadEfer        = (1u << 15);

// Intel VMX Basic Exit Reasons
constexpr uint32_t kReasonExcNmi         = 0;
constexpr uint32_t kReasonIrq            = 1;
constexpr uint32_t kReasonTripleFault    = 2;
constexpr uint32_t kReasonInit           = 3;
constexpr uint32_t kReasonIrqWnd         = 7;
constexpr uint32_t kReasonVirtualNmiWnd  = 8;
constexpr uint32_t kReasonTask           = 9;
constexpr uint32_t kReasonCpuid          = 10;
constexpr uint32_t kReasonHlt            = 12;
constexpr uint32_t kReasonInvd           = 13;
constexpr uint32_t kReasonInvlpg         = 14;
constexpr uint32_t kReasonRdpmc          = 15;
constexpr uint32_t kReasonRdtsc          = 16;
constexpr uint32_t kReasonRsm            = 17;
constexpr uint32_t kReasonVmcall         = 18;
constexpr uint32_t kReasonMovCr          = 28;
constexpr uint32_t kReasonMovDr          = 29;
constexpr uint32_t kReasonIo             = 30;
constexpr uint32_t kReasonRdmsr          = 31;
constexpr uint32_t kReasonWrmsr          = 32;
constexpr uint32_t kReasonEntryFailGuest = 33;
constexpr uint32_t kReasonMwait          = 36;
constexpr uint32_t kReasonMonitor        = 39;
constexpr uint32_t kReasonPause          = 40;
constexpr uint32_t kReasonGdtrIdtr       = 46;
constexpr uint32_t kReasonLdtrTr         = 47;
constexpr uint32_t kReasonEptViolation   = 48;
constexpr uint32_t kReasonRdtscp         = 51;
constexpr uint32_t kReasonWbinvd         = 54;
constexpr uint32_t kReasonXsetbv         = 55;

// Interruptibility state bits
constexpr uint64_t kIntrStiBlocking      = (1ull << 0);
constexpr uint64_t kIntrMovssBlocking    = (1ull << 1);
constexpr uint64_t kIntrNmiBlocking      = (1ull << 3);

// IRQ info bits (identical bit positions in Intel VMENTRY_IRQ_INFO & AMD EVENTINJ)
constexpr uint32_t kIrqValid             = (1u << 31);
constexpr uint32_t kIrqErrValid          = (1u << 11);
constexpr uint32_t kIrqTypeShift         = 8;
constexpr uint32_t kIrqTypeMask          = (7u << 8);
constexpr uint32_t kIrqTypeExtInt        = (0u << 8);
constexpr uint32_t kIrqTypeNmi           = (2u << 8);
constexpr uint32_t kIrqTypeHardExc       = (3u << 8);
constexpr uint32_t kIrqTypeSoftInt       = (4u << 8);

// Segment Access Rights conversion
uint16_t vmcsArToSvmAttr(uint32_t vmcs_ar);
uint32_t svmAttrToVmcsAr(uint16_t svm_attr);

// Populates synthesized VMX capabilities in VcpuInterfaceInfo based on AMD SVM host features.
void populateCapabilities(hvabi::VcpuInterfaceInfo &info, uint64_t host_cr4_allowed1);

// Initializes default reset state for a freshly created vCPU.
void initVcpuState(hvabi::VcpuRwInterface &rw,
                   hvabi::VcpuRoInterface &ro,
                   svm::Vmcb &vmcb,
                   svm::GuestGprs &gprs,
                   uint32_t asid,
                   uint64_t iopm_pa,
                   uint64_t msrpm_pa,
                   uint64_t ncr3);

// Synchronizes dirty VMCS slots, GPRs, and managed MSRs from shared memory into VMCB before VMRUN.
// Strips Intel-only CR4 bits (e.g. CR4.VMXE bit 13) from VMCB while preserving them in guest_cr4_shadow.
void syncVmcsToVmcb(hvabi::VcpuRwInterface &rw,
                    svm::Vmcb &vmcb,
                    svm::GuestGprs &gprs,
                    uint64_t &guest_tsc_aux,
                    uint64_t &guest_xcr0,
                    uint64_t &guest_cr4_shadow,
                    uint64_t host_xcr0_mask,
                    uint64_t host_cr4_valid_mask);

// Enforces all AMD APM Vol 2 §15.5.1 VMCB consistency invariants right before VMRUN
// so hardware cannot reject the VMCB with VMEXIT_INVALID (-1).
void sanitizeVmcb(svm::Vmcb &vmcb, uint64_t host_cr4_valid_mask);

// Result of translating an AMD SVM VM-Exit back to Intel VMX exit fields.
struct ExitAction {
    bool return_to_userspace; // false = host-only exit (INTR/NMI with no kick/AST), re-enter VMRUN
    uint32_t vmx_exit_reason;
};

// Synchronizes guest state & translates AMD SVM VM-Exit into Intel VMCS RO exit slots.
// npt_pte: leaf NPT PTE at exit_info2 when exit_code == kExitNpf (0 if unmapped).
ExitAction syncVmcbToVmcs(const svm::Vmcb &vmcb,
                          const svm::GuestGprs &gprs,
                          uint64_t guest_tsc_aux,
                          uint64_t guest_xcr0,
                          uint64_t guest_cr4_shadow,
                          uint64_t npt_pte,
                          bool kick_or_ast_pending,
                          hvabi::VcpuRwInterface &rw);

// Translates AMD SVM IOIO EXITINFO1 to Intel VMCS_RO_EXIT_QUALIFIC.
uint64_t translateIoioQualification(uint64_t svm_exit_info1);

// Translates AMD SVM NPF EXITINFO1 + leaf NPT PTE to Intel EPT violation EXIT_QUALIFIC.
uint64_t translateNpfQualification(uint64_t svm_exit_info1, uint64_t npt_pte);

// Translates AMD SVM CR read/write exit to Intel MOV_CR EXIT_QUALIFIC.
uint64_t translateCrQualification(uint64_t svm_exit_code, uint64_t svm_exit_info1,
                                  const uint8_t guest_ins[15], uint8_t guest_ins_len);

// Emulates non-masked CLTS (0F 06) and LMSW (0F 01 /6) directly in kernel when
// intercept_cr_write[0] fires for bits not covered by VMCS_CTRL_CR0_MASK.
bool tryEmulateCr0WriteInKernel(svm::Vmcb &vmcb, const hvabi::VcpuRwInterface &rw);

// Masks unsupported/inconsistent host CPUID feature bits written back by userspace VMMs
// after a CPUID VM-exit (e.g. strips PKU/OSPKE on leaf 7.0 because Google QEMU HVF passes
// through host CPUID 7.0 ECX[3] while hardcoding CPUID 0xD.0 EAX &= 0x7, omitting PKRU).
void filterCpuidResult(uint32_t leaf, uint32_t subleaf, uint64_t &rcx);

// Returns true if an Application Processor (vcpu_id > 0) is attempting to enter the x86
// BIOS reset vector (real mode CS=0xf000, base=0xffff0000, RIP=0xfff0) with HLT
// interception enabled and no injected event. Per Intel SDM Vol 3A §8.4.1 / AMD APM
// Vol 2 §14.1, APs start in Wait-for-SIPI and must never execute 0xfffffff0; returning a
// zero-length VMX_REASON_HLT cleanly re-halts APs spuriously woken by buggy VMMs before SIPI.
bool shouldSynthesizeApWaitForSipi(uint32_t vcpu_id, const svm::Vmcb &vmcb);

// Aborts a VM-entry cleanly before VMRUN executes (e.g. kick / AST / deadline / suspend).
// Preserves any pending VMCB EVENTINJ by reporting it in VMCS_RO_IDT_VECTOR_INFO/ERR
// (and VMEXIT_INSTR_LEN for software interrupts) so the VMM re-injects it on the next
// hv_vcpu_run() instead of dropping the interrupt and leaving its APIC ISR bit stuck.
void abortEntryBeforeVmrun(svm::Vmcb &vmcb, hvabi::VcpuRwInterface &rw);

// Maps Hypervisor.framework managed MSR ID (0..153) to architectural x86 MSR address, or 0 if unknown.
uint32_t managedMsrIdToAddr(uint32_t msr_id);

// Returns true if the MSR is safely virtualized/context-switched by SVM and may be unintercepted.
bool isSafeNativeMsr(uint32_t msr_addr);

} // namespace vmx

#endif // AMDZENHV_VMCS_TRANSLATOR_HPP
