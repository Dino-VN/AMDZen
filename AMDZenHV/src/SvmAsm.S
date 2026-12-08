//
// SvmAsm.S — AMD-V (SVM) Ring-0 VMRUN world-switch trampoline for macOS x86_64.
//
// Signature:
//   extern "C" void svm_vmrun_trampoline(
//       uint64_t guest_vmcb_pa,   // %rdi
//       uint64_t host_vmcb_pa,    // %rsi  (4KB page for host vmsave/vmload)
//       svm::GuestGprs *gprs      // %rdx
//   );
//
// Preconditions:
//   - Caller holds interrupts disabled (CLI) on the current CPU.
//   - EFER.SVME == 1 and MSR_VM_HSAVE_PA points to this CPU's 4KB HSAVE page.
//   - Caller saves/restores host CR2, TSC_AUX, XCR0, and FPU/XSAVE state around this call.
//
// World-switch safety:
//   - Saves all System V callee-saved host registers (%rbp, %rbx, %r12-%r15) + args on stack.
//   - Executes CLGI so physical interrupts/NMIs cannot fire mid-transition.
//   - Uses VMSAVE(host_vmcb_pa) / VMLOAD(guest_vmcb_pa) to cleanly swap FS, GS, TR, LDTR,
//     KERNEL_GS_BASE, STAR, LSTAR, CSTAR, SFMASK, SYSENTER_{CS,ESP,EIP}.
//   - Executes VMRUN(guest_vmcb_pa).
//   - On VM-exit, saves guest GPRs, VMSAVE(guest_vmcb_pa), VMLOAD(host_vmcb_pa),
//     executes STGI, restores host callee-saved registers, and returns.
//

.text
.p2align 4
.globl _svm_vmrun_trampoline
_svm_vmrun_trampoline:
    // Save host callee-saved registers
    pushq   %rbp
    movq    %rsp, %rbp
    pushq   %rbx
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    // Save arguments on host stack (VMRUN restores host %rsp from HSAVE automatically)
    pushq   %rdi            // -48(%rbp): guest_vmcb_pa
    pushq   %rsi            // -56(%rbp): host_vmcb_pa
    pushq   %rdx            // -64(%rbp): gprs pointer

    // Block external interrupts and NMIs across the world switch
    clgi

    // Save host hidden segment/syscall state (FS, GS, TR, LDTR, KERNEL_GS_BASE, STAR..SYSENTER)
    movq    %rsi, %rax
    vmsave  %rax

    // Load guest hidden segment/syscall state from guest VMCB
    movq    %rdi, %rax
    vmload  %rax

    // CRITICAL (AMD APM Vol 2 §15.21.1, V_INTR_MASKING = 1):
    // Physical host interrupts (including XNU TLB shootdown IPIs and timer ticks)
    // during guest execution are gated by host RFLAGS.IF at VMRUN!
    // Because GIF == 0 (CLGI is active), STI cannot deliver an interrupt here,
    // and VMRUN will atomically set GIF = 1 upon guest entry with host IF = 1.
    sti

    // Load guest GPRs from *gprs (%rdx). Note %rax is loaded from VMCB by hardware.
    movq    %rdx, %rcx      // temporarily hold gprs pointer in %rcx
    movq    0x00(%rcx), %rbx
    movq    0x10(%rcx), %rdx
    movq    0x18(%rcx), %rsi
    movq    0x20(%rcx), %rdi
    movq    0x28(%rcx), %rbp
    movq    0x30(%rcx), %r8
    movq    0x38(%rcx), %r9
    movq    0x40(%rcx), %r10
    movq    0x48(%rcx), %r11
    movq    0x50(%rcx), %r12
    movq    0x58(%rcx), %r13
    movq    0x60(%rcx), %r14
    movq    0x68(%rcx), %r15
    movq    0x08(%rcx), %rcx

    // %rax already holds guest_vmcb_pa! Enter guest!
    vmrun   %rax

    // ---- VM-EXIT ----
    // Hardware has atomically cleared GIF = 0 and restored host RIP, RSP, RAX
    // (= guest_vmcb_pa), CR0/3/4, EFER, GDTR, IDTR, CS/DS/ES/SS, and host RFLAGS
    // (which has IF = 1). Clear IF immediately while GIF == 0 so host interrupts
    // stay masked until caller finishes restoring FPU/CR2/TSC_AUX and runs STI.
    cli

    // Push guest %rcx briefly so we can load gprs pointer from host stack
    pushq   %rcx
    movq    8(%rsp), %rcx   // gprs pointer (pushed right before clgi)

    movq    %rbx, 0x00(%rcx)
    movq    %rdx, 0x10(%rcx)
    movq    %rsi, 0x18(%rcx)
    movq    %rdi, 0x20(%rcx)
    movq    %rbp, 0x28(%rcx)
    movq    %r8,  0x30(%rcx)
    movq    %r9,  0x38(%rcx)
    movq    %r10, 0x40(%rcx)
    movq    %r11, 0x48(%rcx)
    movq    %r12, 0x50(%rcx)
    movq    %r13, 0x58(%rcx)
    movq    %r14, 0x60(%rcx)
    movq    %r15, 0x68(%rcx)
    popq    %rbx            // guest %rcx
    movq    %rbx, 0x08(%rcx)

    // Pop saved arguments
    popq    %rdx            // gprs (discard)
    popq    %rsi            // host_vmcb_pa
    popq    %rdi            // guest_vmcb_pa

    // Save guest hidden segment/syscall state back into guest VMCB
    movq    %rdi, %rax
    vmsave  %rax

    // Restore host hidden segment/syscall state (including host GS_BASE for XNU %gs!)
    movq    %rsi, %rax
    vmload  %rax

    // Re-enable global interrupts (IF remains 0 until caller executes STI)
    stgi

    // Restore host callee-saved registers and return
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    retq
