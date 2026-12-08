# AMD-V (SVM) Native Hypervisor for macOS x86_64 (`AMDZenHV.kext`)

This document specifies the exact macOS 26.7.3 (Darwin 25.6.0, `xnu-12377.161.15.701.48`)
`Hypervisor.framework` ↔ XNU kernel ABI (verified directly by disassembly of
`/System/Library/Frameworks/Hypervisor.framework/Hypervisor` and
`/System/Library/Kernels/kernel`), together with the AMD-V (SVM) + Nested Page
Tables (NPT) + Intel VMX/VMCS ↔ AMD SVM/VMCB translation design for `AMDZenHV.kext`.

---

## 1. Why macOS `Hypervisor.framework` fails on AMD Zen

- XNU `_hv_support_init` calls `_vmx_hv_support()` (Intel VT-x only) and stores the
  result in `_hv_support_available` (`__DATA`, exposed via `kern.hv_support`).
- On AMD Ryzen (e.g. Ryzen 7 5700X, Family 19h Vermeer), `kern.hv_support == 0`.
- `AppleHV.kext` still registers its trap handlers at boot (so an unentitled call to
  `hv_vm_create` returns `HV_DENIED = 0xfae94007`), and for entitled callers checks
  `_hv_get_support()`, returning `HV_ERROR = 0xfae94001`.
- Merely flipping `_hv_support_available = 1` would cause `AppleHV.kext` to execute
  Intel VMX instructions (`VMXON`, `VMCLEAR`, `VMPTRLD`, `VMWRITE`, `VMLAUNCH`),
  triggering `#UD` and an immediate kernel panic on AMD CPUs.
- Host CPU verification on Ryzen 7 5700X:
  - `CPUID 0x80000001`: `ECX[2] (SVM) = 1`.
  - `CPUID 0x8000000A`: `EAX (SVM rev) = 1`, `EBX (NASID) = 32768`,
    `EDX = 0x101bbcff` (`NP=1`, `LbrVirt=1`, `FlushByAsid=1`, `DecodeAssists=1`,
    `PauseFilter=1`, `AVIC=1`).
  - Ring-0 preflight must additionally verify `MSR 0xC001_0114` (`VM_CR`) bit 4
    (`SVMDIS == 0`) on every logical CPU before enabling `EFER.SVME` (bit 12).

---

## 2. XNU Kernel `hv_support` Interface (Darwin 25.6.0 / xnu-12377)

All `_hv_*` symbols live in `/System/Library/Kernels/kernel` (not exported in public
or `kpi.unsupported` headers; resolved at runtime via Mach-O `LC_SYMTAB` lookup of
`/System/Library/Kernels/kernel` cross-checked against live `_IOLog` and `_lck_mtx_lock`
to derive KASLR slide safely):

| Symbol | Kind | Notes |
|---|---|---|
| `_hv_support_available` | `int` (`__DATA`, writable) | Backing storage for `kern.hv_support` / `_hv_get_support()` |
| `_hv_get_support` | `int (*)(void)` | Returns `_hv_support_available` |
| `_hv_set_traps` | `kern_return_t (*)(hv_trap_type_t, const hv_trap_t *, unsigned)` | `type 0 = HV_TASK_TRAP`, `type 1 = HV_THREAD_TRAP`; returns `KERN_FAILURE (5)` if already set |
| `_hv_release_traps` | `void (*)(hv_trap_type_t)` | Clears trap count under `hv_support_lck_mtx` with `mfence` |
| `_hv_set_callbacks` | `kern_return_t (*)(hv_callbacks_t)` | Passed by value (64 bytes on stack); returns `KERN_FAILURE (5)` if already set |
| `_hv_release_callbacks` | `void (*)(void)` | Zeroes all 8 callbacks and clears `hv_callbacks_enabled` |
| `_hv_set_task_target` | `void (*)(void *)` | Writes `current_task()->hv_task_target` (`+0x5e8`) |
| `_hv_get_task_target` | `void *(*)(void)` | Reads `current_task()->hv_task_target` |
| `_hv_set_thread_target` | `void (*)(void *)` | Writes `current_thread()->hv_thread_target` (`+0x6f0`) |
| `_hv_get_thread_target` | `void *(*)(void)` | Reads `current_thread()->hv_thread_target` |
| `_hv_ast_pending` | `int (*)(void)` | Non-zero if current CPU has pending AST (exit `VMRUN` loop to yield to XNU) |
| `_hv_get_volatile_state` | `int (*)(int)` | Returns non-zero if thread state was externally modified |

### `hv_callbacks_t` layout (64 bytes, verified from XNU callers)

```c
typedef struct {
    void (*dispatch)(void *vcpu);                 // +0x00: _machine_switch_context / _machine_stack_handoff (new thread)
    void (*preempt)(void *vcpu);                  // +0x08: _machine_switch_context / _machine_stack_handoff (old thread)
    void (*suspend)(void);                        // +0x10: _hv_suspend (host sleep)
    void (*thread_destroy)(void *vcpu);           // +0x18: _machine_thread_destroy
    void (*task_destroy)(void *vm);               // +0x20: _machine_task_terminate
    void (*volatile_state)(void *vcpu, int flag); // +0x28: _machine_thread_set_state
    void (*resume)(void);                         // +0x30: _hv_resume (host wake)
    void (*memory_pressure)(void);                // +0x38: reserved / optional (NULL ok)
} hv_callbacks_t;
```

### Safe Handoff from `AppleHV.kext`

Because `_hv_support_available == 0` on AMD CPUs, `AppleHV.kext` refuses every
`hv_vm_create` call and therefore has **zero** live VMs or vCPUs. `AMDZenHV.kext`:
1. Verifies AMD CPU, `CPUID SVM=1 & NP=1`, and `MSR_VM_CR.SVMDIS == 0` on all CPUs.
2. Resolves all `_hv_*` symbols and verifies KASLR slide against two independent
   exported kernel functions (`_IOLog`, `_lck_mtx_lock`) plus `_hv_get_support() == 0`.
3. Initializes per-CPU SVM state (`EFER.SVME = 1`, 4KB aligned `VM_HSAVE_PA`).
4. Calls `_hv_release_traps(0)`, `_hv_release_traps(1)`, `_hv_release_callbacks()` to
   detach the inert Intel-only `AppleHV` handlers, registers `AMDZenHV` callbacks and
   trap tables, and finally publishes `*_hv_support_available = 1` with full barrier.
5. Pins itself permanently once registered (matching `AMDZenPM` / `AMDZenSMC` safety
   policy) and honours `-amdzenhvoff` boot-arg kill-switch.

---

## 3. Exact `Hypervisor.framework` Syscall & Shared-Memory ABI (macOS 26.7.3)

`Hypervisor.framework` invokes XNU via two Mach fast traps:
- `eax = 0x3000000`: `_hv_task_trap(index = rdi, arg = rsi)` → calls `task_traps[index](task_target, arg)`
- `eax = 0x3000001`: `_hv_thread_trap(index = rdi, arg = rsi)` → calls `thread_traps[index](thread_target, arg)`

### 3.1 Task Trap Table (14 entries, indices `0..13`)

| Index | Framework API | `arg` (`rsi`) |
|---|---|---|
| `0` | `hv_vm_create` | `struct { uint64_t flags; uint64_t info_out_uva; } *` |
| `1` | `hv_vm_destroy` | `0` |
| `2` | `hv_vm_space_create` | `uint32_t *asid_out_uva` |
| `3` | `hv_vm_space_destroy` | `uint32_t asid` (by value) |
| `4` | `hv_vm_map` / `hv_vm_map_space` | `struct { uint64_t asid, uva, gpa, size, flags; } *` |
| `5` | `hv_vm_unmap` / `hv_vm_unmap_space` | `struct { uint64_t asid, zero, gpa, size, zero2; } *` |
| `6` | `hv_vm_protect` / `hv_vm_protect_space` | `struct { uint64_t asid, zero, gpa, size, flags; } *` |
| `7` | `hv_vm_sync_tsc` | `uint64_t tsc` (by value) |
| `8` | `hv_vm_add_pio_notifier` | PIO notifier struct ptr |
| `9` | `hv_vm_remove_pio_notifier` | PIO notifier struct ptr |
| `10` | `hv_vm_{lapic,ioapic,atpic}_*` | In-kernel PIC/IOAPIC/LAPIC op struct ptr |
| `11` | `hv_vm_lapic_msi` (fast path) | `(data << 32) \| addr_lo` |
| `12` | `hv_vcpu_create` | `struct { uint64_t vcpuid_out_uva; uint64_t flags; } *` |
| `13` | `hv_vcpu_interrupt` | `uint64_t vcpu_bitmask` (bits `0..63`) |

### 3.2 Thread Trap Table (14 entries, indices `0..13`)

| Index | Framework API | `arg` (`rsi`) |
|---|---|---|
| `0` | `hv_vcpu_run` | `0` |
| `1` | `hv_vcpu_run_until` | `uint64_t deadline` (`mach_absolute_time`) |
| `2` | `hv_vcpu_invalidate_tlb` | `0` |
| `3` | `hv_vcpu_enable_managed_msr(..., true)` | `uint32_t msr_id` |
| `4` | `hv_vcpu_enable_managed_msr(..., false)` | `uint32_t msr_id` |
| `5` | `hv_vcpu_destroy` | `0` |
| `6` | `hv_vcpu_set_space` | `uint32_t asid` |
| `7` | `hv_vmx_vcpu_read_vmcs` / `read_register` / `read_msr` cache miss | `uint32_t vmcs_slot` |
| `8` | `hv_vmx_vcpu_set_shadow_access` | packed `(flags, slot)` |
| `9` | `hv_vmx_vcpu_set_apic_address[_space]` | `struct { uint64_t gpa; uint32_t asid; uint32_t pad; } *` |
| `10` | `hv_vcpu_set_msr_access` | `((uint64_t)access_flags << 32) \| msr_id` |
| `11` | `hv_vcpu_{read,write}_register` DR0–DR6 cache miss | `0` |
| `12` | `hv_vmx_vcpu_get_cap_write_vmcs` cache miss | `uint32_t vmcs_slot` |
| `13` | `hv_vcpu_apic_*` / `hv_vcpu_inject_extint` | In-kernel LAPIC op struct ptr |

### 3.3 `vcpu_interface_info` (280 bytes, `0x118`, copied out by task trap 0)

| Offset | Type | Field |
|---|---|---|
| `0x000` | `uint64_t` | `fpstate_rw_offset` (offset inside `vcpu_rw_interface` region) |
| `0x008` | `uint64_t` | `fpstate_ro_offset` (offset inside `vcpu_ro_interface` region) |
| `0x010` | `uint64_t` | `fpstate_size` (XSAVE area bytes, e.g. 4096) |
| `0x018` | `uint64_t` | `msr_ro_offset` (offset inside `vcpu_ro_interface` region) |
| `0x020` | `uint64_t` | `msr_ro_stride` (bytes per vCPU in `msr_ro` array) |
| `0x028` | `uint64_t` | `HV_VMX_CAP_PINBASED` (cap 0) |
| `0x030` | `uint64_t` | `HV_VMX_CAP_PROCBASED` (cap 1) |
| `0x038` | `uint64_t` | `HV_VMX_CAP_PROCBASED2` (cap 2) |
| `0x040` | `uint64_t` | `HV_VMX_CAP_ENTRY` (cap 3) |
| `0x048` | `uint64_t` | `HV_VMX_CAP_EXIT` (cap 4) |
| `0x050` | `uint64_t` | `HV_VMX_CAP_BASIC` (cap 5) |
| `0x058` | `uint64_t` | `HV_VMX_CAP_TRUE_PINBASED` (cap 6) |
| `0x060` | `uint64_t` | `HV_VMX_CAP_TRUE_PROCBASED` (cap 7) |
| `0x068` | `uint64_t` | `HV_VMX_CAP_TRUE_ENTRY` (cap 8) |
| `0x070` | `uint64_t` | `HV_VMX_CAP_TRUE_EXIT` (cap 9) |
| `0x078` | `uint64_t` | `HV_VMX_CAP_MISC` (cap 10) |
| `0x080` | `uint64_t` | `HV_VMX_CAP_CR0_FIXED0` (cap 11) |
| `0x088` | `uint64_t` | `HV_VMX_CAP_CR0_FIXED1` (cap 12) |
| `0x090` | `uint64_t` | `HV_VMX_CAP_CR4_FIXED0` (cap 13) |
| `0x098` | `uint64_t` | `HV_VMX_CAP_CR4_FIXED1` (cap 14) |
| `0x0a0` | `uint64_t` | `HV_VMX_CAP_VMCS_ENUM` (cap 15) |
| `0x0a8` | `uint64_t` | `HV_VMX_CAP_EPT_VPID_CAP` (cap 16) |
| `0x0b0` | `uint64_t` | `HV_VMX_CAP_PREEMPTION_TIMER` (cap 32) |
| `0x0b8..0x0f8` | `uint64_t[9]` | `hv_vmx_get_msr_info[0..8]` |
| `0x100` | `uint64_t` | `vcpu_rw_interface` (user VA of shared RW mapping) |
| `0x108` | `uint64_t` | `vcpu_ro_interface` (user VA of shared RO mapping) |
| `0x110` | `uint64_t` | `vm_commpage` (user VA of shared TSC commpage) |

### 3.4 Shared Per-vCPU Layouts

- **`vcpu_rw_interface` (stride `0xe18` bytes per vCPU, up to 64 vCPUs):**
  - `+0x000`: `uint64_t dirty_flags`
    - `0x001` VMCS slot dirty (`slot >= 15`)
    - `0x004` managed MSR dirty
    - `0x008` control/TSC/FP/DR dirty
    - `0x010` VMCS control/core slot dirty (`slot 1..14`)
    - `0x020` `XCR0` dirty
    - `0x040` `DR0..DR6` dirty
    - `0x080` FP/XSAVE state dirty
    - `0x100` TSC dirty
  - `+0x008`: `uint64_t vmcs_slots[93]` (`slots 1..91` stored at `0x008 + slot*8`, i.e. `vmcs_slots[slot - 1]`; `0x008 + 93*8 = 0x2f0`)
  - `+0x2f0`: `uint64_t vmcs_valid[2]` (128-bit bitmap of valid slots)
  - `+0x300`: `uint64_t vmcs_dirty[2]` (128-bit bitmap of dirty slots)
  - `+0x7d0`: `uint64_t msr_values[144]` (`msr_id 0..0x8f`)
  - `+0xc50`: `uint64_t msr_dirty[3]` (192-bit bitmap)
  - `+0xc68`: `uint64_t tsc_value`
  - `+0xc70`: `uint64_t tsc_offset_extra`
  - `+0xc78`: `uint64_t tsc_relative`
  - `+0xc80`: `uint64_t regs[51]` (`hv_x86_reg_t` `0..50`, ends at `0xe18`)

- **`vcpu_ro_interface` (stride `0x6d8` bytes per vCPU):**
  - `+0x000`: `uint64_t exec_time`
  - `+0x008`: `uint64_t idle_time`
  - `+0x010`: `uint64_t tsc_scale` (`0` = 1:1 unscaled)
  - `+0x018`: `uint64_t tsc_flags` (bit 1 = relative TSC mode)
  - `+0x058`: `uint8_t msr_hw_index[144]` (`0xff` = read from `vcpu_rw->msr_values[msr_id]`)
  - `+0x0e8`: `uint8_t dr_valid` (bit 0 = DR0–DR6 cached in `vcpu_rw->regs[41..47]`)
  - `+0x0f0`: `uint8_t cap_mask_flag`
  - `+0x0f1`: `uint64_t vmcs_cap_mask0[93]` (unaligned packed array!)
  - `+0x3d9`: `uint64_t vmcs_cap_mask1[93]` (unaligned packed array!)
  - `+0x6c1`: `uint64_t vmcs_cap_valid[2]` (ends at `0x6d1`, padded to `0x6d8`)

- **`vm_commpage` (4KB shared page):**
  - `+0x00`: `uint64_t tsc_base`
  - `+0x08`: `uint64_t tsc_offset`
  - `+0x10`: `uint32_t generation` (must be non-zero or `hv_vmx_tsc_clock` spins)

---

## 4. Intel VMX/VMCS ↔ AMD SVM/VMCB Translation Architecture

### 4.1 Capabilities Advertised to Guests (QEMU / Android Emulator / UTM)

We synthesize conservative, truthful VMX capability MSRs corresponding to features
that AMD SVM + NPT natively support:
- **Pin-based:** `PIN_BASED_INTR` (ext-int exit), `PIN_BASED_NMI` (NMI exit),
  `PIN_BASED_VIRTUAL_NMI`.
- **Primary Proc-based:** `CPU_BASED_IRQ_WND`, `CPU_BASED_TSC_OFFSET`, `CPU_BASED_HLT`,
  `CPU_BASED_INVLPG`, `CPU_BASED_MWAIT`, `CPU_BASED_RDPMC`, `CPU_BASED_RDTSC`,
  `CPU_BASED_CR3_LOAD`, `CPU_BASED_CR3_STORE`, `CPU_BASED_CR8_LOAD`,
  `CPU_BASED_CR8_STORE`, `CPU_BASED_MOV_DR`, `CPU_BASED_UNCOND_IO`,
  `CPU_BASED_IO_BITMAPS`, `CPU_BASED_MSR_BITMAPS`, `CPU_BASED_MONITOR`,
  `CPU_BASED_PAUSE`, `CPU_BASED_SECONDARY_CTLS`.
- **Secondary Proc-based:** `CPU_BASED2_EPT` (backed by AMD NPT),
  `CPU_BASED2_RDTSCP`, `CPU_BASED2_WBINVD`, `CPU_BASED2_UNRESTRICTED` (AMD SVM
  natively supports real-mode / unrestricted guest under NPT!), `CPU_BASED2_RDRAND`,
  `CPU_BASED2_RDSEED`, `CPU_BASED2_XSAVES_XRSTORS`.
  *(We intentionally do NOT advertise `CPU_BASED2_VIRTUAL_APIC`, `APIC_REG_VIRT`,
  `VIRT_INTR_DELIVERY`, `VPID`, `PML`, or `VMCS_SHADOW` so QEMU uses its clean
  userspace LAPIC + MMIO NPT-fault path.)*
- **Entry/Exit controls:** `VMENTRY_GUEST_IA32E`, `VMENTRY_LOAD_EFER`,
  `VMENTRY_LOAD_PAT`, `VMEXIT_HOST_IA32E`, `VMEXIT_ACK_INTR`, `VMEXIT_SAVE_EFER`,
  `VMEXIT_LOAD_EFER`, `VMEXIT_SAVE_PAT`, `VMEXIT_LOAD_PAT`.
- **CR0/CR4 fixed masks:** Unrestricted guest allows `CR0_FIXED0 = 0`, `CR0_FIXED1 = 0xffffffff`,
  `CR4_FIXED0 = 0`, `CR4_FIXED1 = host_supported_cr4_bits`.

### 4.2 Segment Access Rights Conversion

- **Intel VMCS AR (`uint32_t`)**:
  - Bits `0..3`: Type, bit `4`: S, bits `5..6`: DPL, bit `7`: P,
    bit `12`: AVL, bit `13`: L, bit `14`: D/B, bit `15`: G, bit `16`: Unusable.
- **AMD VMCB Attrib (`uint16_t`)**:
  - Bits `0..3`: Type, bit `4`: S, bits `5..6`: DPL, bit `7`: P,
    bit `8`: AVL, bit `9`: L, bit `10`: D/B, bit `11`: G.
  - Unusable segment in VMCB is represented by `attrib == 0` (P=0).
- Conversion formulas:
  - `vmcs_ar_to_svm_attr(ar) = (ar & (1u << 16)) ? 0 : ((ar & 0xffu) | ((ar >> 4) & 0x0f00u))`
  - `svm_attr_to_vmcs_ar(attr) = (attr == 0) ? (1u << 16) : ((attr & 0xffu) | ((attr & 0x0f00u) << 4))`

### 4.3 VM-Exit Translation (AMD SVM `EXITCODE` → Intel `VMCS_RO_EXIT_REASON`)

| AMD SVM `EXITCODE` | Intel `VMCS_RO_EXIT_REASON` | Qualification & Metadata |
|---|---|---|
| `0x060` (`VMEXIT_INTR`) | `VMX_REASON_IRQ (1)` | Host interrupt; exit to userspace only if preemption/interrupt requested, else re-enter |
| `0x061` (`VMEXIT_NMI`) | `VMX_REASON_IRQ (1)` | Re-enter after host handles NMI (`STGI`) |
| `0x064` (`VMEXIT_VINTR`) | `VMX_REASON_IRQ_WND (7)` | Clear `V_IRQ` / `INTERCEPT_VINTR` |
| `0x072` (`VMEXIT_CPUID`) | `VMX_REASON_CPUID (10)` | `VMCS_RO_VMEXIT_INSTR_LEN = next_rip - rip` (2) |
| `0x078` (`VMEXIT_HLT`) | `VMX_REASON_HLT (12)` | `instr_len = 1` |
| `0x07b` (`VMEXIT_IOIO`) | `VMX_REASON_IO (30)` | Translate `EXITINFO1` (port, size, dir, string, rep) to Intel IO qualification; `instr_len = EXITINFO2 - rip` |
| `0x07c` (`VMEXIT_MSR`) | `VMX_REASON_RDMSR (31)` / `WRMSR (32)` | `EXITINFO1 == 0` → RDMSR, `1` → WRMSR; `instr_len = 2` |
| `0x07f` (`VMEXIT_SHUTDOWN`) | `VMX_REASON_TRIPLE_FAULT (2)` | Triple fault |
| `0x08d` (`VMEXIT_XSETBV`) | `VMX_REASON_XSETBV (55)` | `instr_len = 3` |
| `0x000..0x00f` (`READ_CR0..15`) / `0x010..0x01f` (`WRITE_CR0..15`) | `VMX_REASON_MOV_CR (28)` | Encode CR#, access type (0=MOV to CR, 1=MOV from CR), GPR from `EXITINFO1` (DecodeAssists) |
| `0x040..0x05f` (`EXCP 0..31`) | `VMX_REASON_EXC_NMI (0)` | Populate `VMCS_RO_VMEXIT_IRQ_INFO` + `VMCS_RO_VMEXIT_IRQ_ERROR` + `EXIT_QUALIFIC` (`CR2` for `#PF`) |
| `0x400` (`VMEXIT_NPF`) | `VMX_REASON_EPT_VIOLATION (48)` | `VMCS_GUEST_PHYSICAL_ADDRESS = EXITINFO2`; translate NPF error bits (`P`, `W`, `U`, `I/D`) to Intel EPT qualification (`R=0x1, W=0x2, X=0x4`, readable/writable/exec bits `3..5`, linear valid bit 7) |
| `0x077` (`VMEXIT_PAUSE`) | `VMX_REASON_PAUSE (40)` | Yield/return |
| `0x079` (`VMEXIT_INVLPG`) | `VMX_REASON_INVLPG (14)` | `EXIT_QUALIFIC = EXITINFO1` |
| `0x06e` (`VMEXIT_RDTSC`) / `0x087` (`VMEXIT_RDTSCP`) | `VMX_REASON_RDTSC (16)` / `RDTSCP (51)` | `instr_len = 2` / `3` |
| `0x08a` (`VMEXIT_MONITOR`) / `0x08b` (`VMEXIT_MWAIT`) | `VMX_REASON_MONITOR (39)` / `MWAIT (36)` | `instr_len = 3` |

### 4.4 Interrupt & Exception Injection

- **VM-Entry (`VMCS_CTRL_VMENTRY_IRQ_INFO` → VMCB `EVENTINJ`):**
  - Intel bit 31 = Valid, bit 11 = ErrorCodeValid, bits `10:8` = Type (`0=ExtInt, 2=NMI, 3=Exc, 4=SoftInt`), bits `7:0` = Vector.
  - AMD VMCB `EVENTINJ` uses the **exact same bit layout** for bits `31, 11, 10:8, 7:0` (`EVENTINJ[63:32]` = error code)!
  - For software interrupts (`type == 4`), set VMCB `nRIP = guest_rip + VMCS_CTRL_VMENTRY_INSTR_LEN`.
  - Clear `VMCS_CTRL_VMENTRY_IRQ_INFO` bit 31 on VM-exit so it is not re-injected.
- **Interrupted Delivery (`VMCB EXITINTINFO` → `VMCS_RO_IDT_VECTORING_INFO`):**
  - Copy `EXITINTINFO[31:0]` to `VMCS_RO_IDT_VECTORING_INFO` and `EXITINTINFO[63:32]` to `VMCS_RO_IDT_VECTORING_ERROR`.
- **Interrupt Window (`CPU_BASED_IRQ_WND`):**
  - When QEMU sets `CPU_BASED_IRQ_WND` (bit 2 of primary proc controls), set VMCB `V_IRQ = 1`, `V_INTR_PRIO = 0`, `V_IGN_TPR = 1`, `V_INTR_VECTOR = 0` and enable `INTERCEPT_VINTR` (control word 3 bit 4). The CPU exits with `VMEXIT_VINTR` as soon as `RFLAGS.IF == 1` and interrupt shadow clears, which translates directly to `VMX_REASON_IRQ_WND (7)`!

---

## 5. AMD NPT (Nested Page Tables) Memory Management

- Uses standard 4-level x86-64 page tables (PML4 → PDPT → PD → PT), 4KB pages:
  - Bit 0: `Present` (required for any access; cleared for `HV_MEMORY_NONE`)
  - Bit 1: `Write` (`HV_MEMORY_WRITE`)
  - Bit 2: `User` (**MUST ALWAYS BE SET (`1`)** on all 4 levels in AMD NPT, because AMD hardware checks NPT entries as user-mode accesses regardless of guest CPL!)
  - Bit 63: `NX` (`!(flags & HV_MEMORY_EXEC)`)
- User memory pinning:
  - `hv_vm_map(uva, gpa, size, flags)` creates an `IOMemoryDescriptor::withAddressRange(uva, size, kIODirectionInOut, current_task())`, calls `prepare()`, walks physical 4KB segments via `getPhysicalSegment()`, and populates the 4-level NPT.
  - Region records are stored per address space (`asid`, max 64 spaces per VM) and cleanly completed/released on `hv_vm_unmap` or `hv_vm_destroy` / `task_destroy`.
  - Any unmap or permission reduction bumps the space's NPT generation counter so every vCPU flushes its TLB (`VMCB TLB_CONTROL = 1` or `3` with `FlushByAsid`) on next `VMRUN`.

---

## 6. World-Switch Safety Protocol (`SvmAsm.S`)

1. Disable interrupts (`cli`) and check `_hv_ast_pending()` / vCPU interrupt flag before entering guest.
2. Save host `FS_BASE`, `GS_BASE`, `KERNEL_GS_BASE`, `STAR`, `LSTAR`, `CSTAR`, `SFMASK`, `SYSENTER_*`, `TR`/`LDTR` (via `vmsave` into host save area), and host `XCR0`/FPU state (via `xsave`/`fxsave` if guest modified FPU).
3. Load guest `VMCB` physical address into `%rax`, execute `clgi` (blocks external interrupts & NMIs during transition while leaving `IF` cleanly managed by VMRUN), `vmload %rax`, restore guest GPRs (`rbx..r15`, `rcx`, `rdx`, `rsi`, `rdi`, `rbp`), execute **`vmrun %rax`**.
4. On VM-exit: hardware atomically restores host `RIP`, `RSP`, `RAX`, `CR0`, `CR3`, `CR4`, `EFER`, `GDTR`, `IDTR`, `CS`, `DS`, `ES`, `SS`, `RFLAGS` from `VM_HSAVE_PA`.
5. Immediately save guest GPRs to guest context struct, `vmsave %rax` (saves guest `FS`/`GS`/`TR`/`LDTR`/`KERNEL_GS_BASE`/`STAR`/`LSTAR`/`CSTAR`/`SFMASK`/`SYSENTER`), `vmload` host state from host save area, restore callee-saved host registers, execute `stgi` (re-enable global interrupts), restore host `XCR0`/FPU, and `sti`.
6. Check `EXITCODE`:
   - If `VMEXIT_INTR` or `VMEXIT_NMI`: host interrupts are serviced right after `stgi; sti`. If `_hv_ast_pending()` or `vcpu->kicked` is set (from `hv_vcpu_interrupt` or deadline reached), return `HV_SUCCESS` with `VMX_REASON_IRQ (1)`; otherwise loop immediately back into `VMRUN` for near-native speed!
   - Otherwise translate VM-exit into `vcpu_rw_interface` VMCS slots & GPRs and return `HV_SUCCESS` to userspace!

---

## 7. Build, Testing, and Verification Strategy

- Pure model/logic components (`VmcsTranslator`, `NptTable`, `HvAbiLayout`) compile both
  in kernel (`-mkernel`) and in host unit tests (`tests/test_svm_vmcs.cpp`,
  `tests/test_npt.cpp`) under `-fsanitize=address,undefined`.
- `make check` runs `tools/linkcheck.sh` on `build/AMDZenHV.kext` verifying **100% of
  undefined symbols** resolve against installed KernelCollections using ONLY standard
  Apple KPIs (`com.apple.kpi.bsd`, `iokit`, `libkern`, `mach`, `unsupported`) — zero
  private KPI links and zero external kext build dependencies.
- Boot-arg `-amdzenhvoff` disables `AMDZenHV.kext` completely before touching any MSR
  or XNU symbol.
- Boot-arg `-amdzenhvprobe` runs in read-only diagnostic mode (probes CPUID + `VM_CR`
  + kernel symbol resolution, publishes results to IORegistry / `kern.amdzenhv.*`, and
  does **not** enable SVM or replace `AppleHV`), following the exact `-amdzenro` safety
  pattern established by `AMDZenPM`.
