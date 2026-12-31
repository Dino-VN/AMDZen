# AMDZen

[Tiếng Việt](README.vi.md) · [Releases](https://github.com/Dino-VN/AMDZen/releases)

[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20the%20project-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/dinovn)

**Quick links:** [Requirements](#requirements) · [What works](#what-works) · [Install](#install) · [Verify](#check-that-it-loaded) · [Configuration](#configuration) · [Monitoring](#monitoring-and-runtime-control) · [SMC keys](#smc-keys-amdzensmckext) · [CC6 idle](#cc6-idle-hook) · [Hypervisor](#amd-v-svm-hypervisor-amdzenhvkext) · [Build](#build-from-source) · [Support](#support)

Native macOS kernel extensions (x86_64, macOS 11 to 26) for AMD Zen CPUs
(families 17h, 18h Hygon, 19h and 1Ah) on OpenCore: in-kernel power and
frequency management, hardware sensors, VirtualSMC telemetry, and native
AMD-V (SVM) `Hypervisor.framework` virtualization.

The project ships three kexts:

| Kext | What it does | Depends on |
|---|---|---|
| `AMDZenPM.kext` | In-kernel CPU power/frequency management (ACPI PCC CPPC, MSR CPPC, legacy P-states, CC6 idle hook) and Tctl/Tdie/RAPL/SVI2 sensors | nothing |
| `AMDZenSMC.kext` | VirtualSMC plugin publishing AMDZenPM temperature, power, voltage, and current readings as standard SMC keys | Lilu, VirtualSMC, AMDZenPM |
| `AMDZenHV.kext` | Native AMD-V (SVM) + 4-level NPT backend for macOS `Hypervisor.framework` (`kern.hv_support=1`) | nothing |

## Requirements

- **macOS 11 Big Sur to macOS 26 Tahoe** (Darwin 20–25, x86_64).
- **OpenCore** on an AMD Zen CPU (families `17h`, `18h`, `19h`, `1Ah`).
- For `AMDZenHV.kext`: **SVM Mode** enabled in BIOS. No boot-args required.
- For `AMDZenSMC.kext`: [Lilu](https://github.com/acidanthera/Lilu/releases) and
  [VirtualSMC](https://github.com/acidanthera/VirtualSMC/releases).
- **No conflicting AMD power/sensor kexts:** remove or disable
  `AMDRyzenCPUPowerManagement.kext` and `SMCAMDProcessor.kext` (and never inject
  Intel's `SMCProcessor.kext`).

## What works

Hardware-verified on a **Ryzen 7 5700X** (Zen 3, Vermeer) running **macOS 26.7.3 (25G342)** on OpenCore.

### Power management & sensors (`AMDZenPM` / `AMDZenSMC`)

| Function | Linux reference | Registers | Status |
|---|---|---|---|
| Tctl / Tdie / per-CCD temperature | `k10temp` | SMN `0x59800`, CCD `+0x154 / 0x300 / 0x308 / 0x1F0` | Works |
| Package & per-core energy / power | `rapl`, `amd_energy` | MSR `C001_0299 / 029A / 029B` | Works |
| Vcore / VSoC / current (SVI2) | `zenpower` | SMN `0x5A00C / 0x5A010 / 0x5A014 / 0x6F038` | Works |
| Effective frequency, load, IPC | `aperfmperf`, turbostat | `APERF / MPERF / TSC / IRPERF` | Works |
| Autonomous CPPC + EPP (ACPI PCC) | `amd-pstate` (PCC) | `_CPC` / PCCT shared memory, native macOS signals | Works |
| CPPC + EPP (MSR) | `amd-pstate` (MSR) | MSR `C001_02B0..02B4` | Works |
| Legacy P-state governors | `acpi-cpufreq` | MSR `C001_0061..006B` (`schedutil` / `ondemand` / `conservative`) | Works |
| CC6 deep idle hook | `acpi_idle` | `CStateAddr + k`, MWAIT C1 / CC6 (87.5% idle residency on 5700X) | Works (sleep/wake untested) |
| VirtualSMC keys (`AMDZenSMC`) | — | `TC0D`, `TC0P`, `TCXc`, `TC0c..TC7c`, `PCPT`, `PCPC`, `VC0C`, `VCSC`, `IC0C` | Works |
| SVI3 telemetry (Zen 4 / Zen 5) | — | No public documentation | Not implemented |

### Native Hypervisor (`AMDZenHV`)

| Feature | Status | Notes |
|---|---|---|
| `kern.hv_support=1` (`Hypervisor.framework`) | Works | System-wide native AMD-V (SVM) + 4-level NPT + VMX/VMCS ↔ SVM/VMCB translation |
| Android Studio AVD / QEMU HVF | Works | Verified booting Android 17 QPR2 (`Pixel 10 Pro`, 16KB pages, Play Store) at near-native CPU speed |
| Multi-vCPU SMP, targeted IPIs (`_cpu_interrupt`), VMCB clean bits | Works | Zero `VMEXIT_INVALID`, clean VM start/stop lifecycle |
| Public Apple KPIs only | Works | Zero dependency on `com.apple.kpi.private` or Lilu |

Register details and architecture notes are in [`docs/research/`](docs/research/).

## Install

Keep a bootable copy of your current EFI on a USB stick before making changes.

### Installer script (recommended)

Run this single command in Terminal — it fetches the interactive CLI from GitHub,
downloads the prebuilt `.zip` from [Releases](https://github.com/Dino-VN/AMDZen/releases/latest),
shows a full install plan before touching anything, and installs/updates your
OpenCore EFI automatically (no Xcode or Python required):

```sh
curl -fsSL https://raw.githubusercontent.com/Dino-VN/AMDZen/main/install.sh | bash
```

What the installer does for you:

1. detects the EFI partition OpenCore booted from (with interactive selection or custom path);
2. lets you pick which kexts to install or update (`AMDZenPM.kext`, `AMDZenSMC.kext`, `AMDZenHV.kext`);
3. checks OpenCore `Misc → Security → Vault` before editing;
4. previews the exact **Install Plan** and asks for confirmation before making any change;
5. backs up `config.plist` and every replaced/removed kext to `~/Desktop/AMDZen-backup-<date>/`;
6. copies the selected kexts into `EFI/OC/Kexts`, updates `Kernel → Add` in the proper load order, detects conflicting `AMDRyzenCPUPowerManagement.kext` / `SMCAMDProcessor.kext`, and validates `config.plist` with `plutil -lint`.

Useful flags (when running `./install.sh` or `curl ... | bash -s -- <flags>`):
`--dry-run` previews changes without writing, `--force` reinstalls the same version,
`--version v0.0.5` fetches a specific release, `--efi /Volumes/EFI` skips EFI selection,
`--status` prints live kext and hypervisor status.

### Manual install

Download `AMDZen-<version>.zip` from [Releases](https://github.com/Dino-VN/AMDZen/releases).

1. Mount your OpenCore EFI partition:

   ```sh
   diskutil list
   sudo diskutil mount disk0s1
   ```

2. Disable or remove conflicting kexts (`AMDRyzenCPUPowerManagement.kext`,
   `SMCAMDProcessor.kext`, `SMCProcessor.kext`) from `EFI/OC/Kexts` and
   `config.plist → Kernel → Add`.

3. Copy the kexts you want (`AMDZenPM.kext`, `AMDZenSMC.kext`, `AMDZenHV.kext`)
   into `EFI/OC/Kexts`.

4. Add them to `Kernel → Add` in this order:

   | # | BundlePath | ExecutablePath | MinKernel | Notes |
   |---|---|---|---|---|
   | 1 | `Lilu.kext` | `Contents/MacOS/Lilu` | | Only required if using `AMDZenSMC.kext` |
   | 2 | `VirtualSMC.kext` | `Contents/MacOS/VirtualSMC` | | Only required if using `AMDZenSMC.kext` |
   | 3 | `AMDZenPM.kext` | `Contents/MacOS/AMDZenPM` | `20.0.0` | Does not require Lilu |
   | 4 | `AMDZenSMC.kext` | `Contents/MacOS/AMDZenSMC` | `20.0.0` | Must load after `VirtualSMC` and `AMDZenPM` |
   | 5 | `AMDZenHV.kext` | `Contents/MacOS/AMDZenHV` | `20.0.0` | Standalone; no Lilu and no boot-args required |

   For every entry: `PlistPath` = `Contents/Info.plist`, `Arch` = `x86_64`, `Enabled` = `true`.

5. Save, unmount EFI, and reboot.

### Check that it loaded

```sh
kmutil showloaded --list-only | grep AMDZen
sysctl kern.hv_support kern.amdzenhv
sysctl kern.amdzen.governor kern.amdzen.profile kern.amdzen.idle_mode
ioreg -l -w0 -c AMDZenPM | grep -A30 '"Sensors"'
```

Expected:
- `AMDZenPM`: `kern.amdzen.governor` reports `active` (CPPC) or `schedutil` (legacy), and `Sensors` shows live temperatures/power.
- `AMDZenSMC`: `ioreg -l -w0 -c AMDZenSMC` shows `Status = "active"` and published `SMCKeys`.
- `AMDZenHV`: `kern.hv_support: 1` and `kern.amdzenhv.status: active` (`vmexits_invalid: 0`).

| Symptom | What to do |
|---|---|
| `AMDZenPM` reports `block_reason = conflict` | Disable `AMDRyzenCPUPowerManagement.kext` and `SMCAMDProcessor.kext` in `config.plist` |
| `AMDZenHV` reports `svm-disabled-in-bios` | Enable **SVM Mode** (AMD-V) in motherboard BIOS |
| Need to bypass a kext at boot | Add `-amdzenoff` (PM), `-amdzensmcoff` (SMC), `-amdzenhvoff` (HV), or `amdzen.idle=0` (CC6 hook) in OpenCore boot-args |

## Configuration

Settings for `AMDZenPM` are applied in order of priority: boot-arg, then keys in
`Info.plist → IOKitPersonalities`, then built-in defaults.

| Boot-arg | Meaning |
|---|---|
| `-amdzenoff` | Do not load `AMDZenPM` |
| `-amdzensmcoff` | Do not start `AMDZenSMC` |
| `-amdzenhvoff` | Emergency kill-switch: do not load `AMDZenHV` |
| `-amdzenro` | `AMDZenPM` monitor-only mode; block all control writes, including PCC |
| `-amdzennocppc` | Disable CPPC selection; retain legacy P-state backend |
| `amdzen.gov=<name>` | `performance`, `powersave`, `schedutil`, `ondemand`, `conservative`, `userspace`, `active` (CPPC only), `none` or `auto` |
| `amdzen.boost=0\|1` | Force boost off or on (default: preserve BIOS boot setting) |
| `amdzen.epp=0..255` | EPP for `active` mode (default follows detected CPU profile) |
| `amdzen.profile=<name>` | CPU power profile: `auto` (default), `desktop`, `mobile-perf`, `mobile-eco`, `workstation` |
| `amdzen.ac=-1\|0\|1` | AC power override (`-1` auto from macOS, `0` battery, `1` AC) |
| `amdzen.lpm=-1\|0\|1` | Low Power Mode override (`-1` auto, `0` off, `1` on) |
| `amdzen.thermal=0..3` | Thermal cap source: `0` off, `1` macOS warning, `2` real CPU `Tdie`, `3` auto (default) |
| `amdzen.tjmax=<°C>` | Custom `TjMax` thermal cap target in °C (`50..115`; default follows detected CPU model) |
| `amdzen.period=<ms>` | Legacy governor sampling period (default `40`) |
| `amdzen.force=1` | Take control even when a conflicting kext is loaded |
| `amdzen.smn=1` | Read SMN sensors even when a conflicting kext is loaded (risky) |
| `amdzen.pstatewrite=1` | Allow editing P-state definitions (FID/DID/VID) via user client |
| `amdzen.idle=auto\|0\|1\|2\|3` | CC6 idle hook: `auto` (default), `0` off, `1` HLT, `2` MWAIT C1, `3` CC6 + MWAIT C1 |

`auto` selects `schedutil` on legacy P-states and `active` on CPPC. On CPUs without CPPC MSRs (including Ryzen 7 5700X), **CPPC over ACPI PCC is on by default** when discovery and capability checks pass. Both `cppc-pcc` and `cppc-msr` run the same adaptive native policy (50 ms active, 100 ms quiet) guided by scheduler urgency, per-CPU idle-derived busy load (with SMT sibling aggregation), AC/battery power, real CPU `Tdie` thermal safety cap, and Low Power Mode.

### Governor sampling

With an active idle hook, legacy dynamic governors use coherent per-CPU idle accounting by default (`GovIdleSampling`, `amdzen.govidle`, or `kern.amdzen.gov_idle_sampling`). The default governor period is **40 ms**, and `schedutil` requests the fastest allowed P-state at **60% busy or above** (`FastUpPct`, `amdzen.fastup`, or `kern.amdzen.fast_up_pct`; `0` disables fast-up). `Sensors.GovSource` reports `idle`, `aperf`, or `hold`.

## Monitoring and runtime control

```sh
sysctl kern.amdzen                              # all AMDZenPM values
sudo sysctl kern.amdzen.governor=ondemand
sudo sysctl kern.amdzen.boost=0                 # -1 = return to BIOS setting
sudo sysctl kern.amdzen.limit_slow=1            # slowest allowed P-state index
sudo sysctl kern.amdzen.idle_mode=2             # 0/1 HLT, 2 MWAIT C1, 3 CC6 (-1 = no hook)
sudo sysctl kern.amdzen.idle_threshold_us=500   # predicted idle threshold for CC6
sysctl kern.hv_support kern.amdzenhv            # AMDZenHV status & VM-exit counters
ioreg -l -w0 -c AMDZenPM | grep -A40 '"Sensors"'
/usr/bin/log show --last boot --predicate 'eventMessage CONTAINS "AMDZen"'
```

For tools, `AMDZenPMUserClient` exposes `AMDZenInfo` and `AMDZenSample` (see [`AMDZenPM/src/AMDZenShared.h`](AMDZenPM/src/AMDZenShared.h)). For other kexts, `AMDZenPM` exports `AMDZenPM_copyInfo()` and `AMDZenPM_copySample()` (`OSBundleCompatibleVersion` `0.0.1`).

## SMC keys (`AMDZenSMC.kext`)

`AMDZenSMC.kext` is a VirtualSMC plugin that publishes AMDZenPM telemetry as standard SMC keys so iStat Menus, Stats, and HWMonitorSMC2 read them natively.

| Key | Type | Value | Published when |
|---|---|---|---|
| `TC0D` | `sp78` | Tdie (Stats' first choice for "CPU") | Tctl readable |
| `TC0P`, `TC0p` | `sp78` | Tctl | Tctl readable |
| `TCXc` | `sp78` | hottest CCD (Tccd), else Tctl | Tctl readable |
| `TC0c`..`TC7c` | `sp78` | per-core CCD temperature | single-CCD parts (<= 8 cores) |
| `PCPT`, `PCPR` | `sp96` | package power (RAPL) | RAPL readable |
| `PCPC`, `PC0C` | `sp96` | sum of per-core power | per-core energy MSR readable |
| `VC0C` | `sp3c` | Vcore (SVI2), else highest per-core VID | SVI2 or `C001_0293` |
| `VCSC` | `flt` | VSoC (SVI2) | SVI2 non-zero |
| `IC0C` | `flt` | core current estimate (SVI2) | SVI2 non-zero |

- Integer-only encoding (verified 0 SSE/AVX/x87/MMX instructions in `make check`), refreshed every 1000 ms.
- Once keys are registered with VirtualSMC, `AMDZenSMC` stays pinned until reboot (use `-amdzensmcoff` when developing `AMDZenPM`).

## CC6 idle hook

Without a power-management kext, macOS idles AMD CPUs with `sti; hlt` (shallow CC1). `AMDZenPM` installs a custom idle routine via `pmKextRegister` so idle cores enter power-gated **CC6**:

- Reads `CStateAddr + k` (from MSR `C001_0073` and ACPI `_CST` / `C001_0296`) with interrupts masked, like Linux `acpi_idle`.
- Enters CC6 when a core's predicted idle length >= `kern.amdzen.idle_threshold_us` (default `100 µs` on desktop; benchmark with `sudo sh tools/idlebench.sh`), otherwise uses MWAIT C1 or HLT.
- Installed only on Darwin 20–25, bare metal (not under a hypervisor), with ARAT + invariant TSC, no `-amdzenro`, and no conflicting PM kext.
- Cannot be unloaded once installed. If a machine hangs at boot or wake, disable with `amdzen.idle=0`.

Compare idle power across modes:

```sh
sudo sysctl kern.amdzen.idle_mode=1; sleep 30; sysctl kern.amdzen.cores_power_mw kern.amdzen.pkg_power_mw   # HLT
sudo sysctl kern.amdzen.idle_mode=2; sleep 30; sysctl kern.amdzen.cores_power_mw kern.amdzen.pkg_power_mw   # MWAIT C1
sudo sysctl kern.amdzen.idle_mode=3; sleep 30; sysctl kern.amdzen.cores_power_mw kern.amdzen.pkg_power_mw   # CC6
ioreg -l -w0 -c AMDZenPM | grep -E 'CC6Residency|C1Residency|IdleEntries'
```

## AMD-V (SVM) Hypervisor (`AMDZenHV.kext`)

`AMDZenHV.kext` enables system-wide macOS `Hypervisor.framework` (`kern.hv_support=1`) on AMD Zen CPUs so hypervisor apps (Android Studio AVDs / QEMU HVF, UTM, etc.) run natively on AMD-V (SVM):

- **Zero boot-args required:** enable **SVM Mode** in BIOS, install `AMDZenHV.kext` via `install.sh` or OpenCore `Kernel → Add`, and reboot.
- **Emergency kill-switch:** add `-amdzenhvoff` to `boot-args` to disable loading completely.
- **Architecture:** KASLR-verified XNU `hv_task_trap` / `hv_thread_trap` / `hv_callbacks` registration, 4-level AMD Nested Page Tables (NPT), full Intel VMX/VMCS ↔ AMD SVM/VMCB translation, AMD APM §15.15.3 VMCB clean bits, targeted single-CPU `_cpu_interrupt` IPIs, lock-free NPT hot path, and atomic `VmInstance` / `VcpuInstance` teardown refcounting.
- Full macOS 26.7.3 ABI disassembly and architecture notes: [`docs/research/amd-svm-hv.md`](docs/research/amd-svm-hv.md).

## Safety design

- Every MSR is probed with `rdmsr_carefully` across all online CPUs before use; writes happen only after all-CPU verification.
- **HWCR:** only bit 25 (`CpbDis`) and bit 30 (`IRPerfEn`) are ever touched.
- **P-state editing:** disabled unless `amdzen.pstatewrite=1` is set; restricted to SVI2 family 17h/19h within 400–6000 MHz and 700–1450 mV.
- **Public KPIs only:** `AMDZenPM` and `AMDZenHV` link exclusively against public Apple KPIs (offline-checked by `tools/linkcheck.sh`).

## Build from source

Requires Xcode (macOS SDK) and clang; no Xcode project file is needed.

```sh
make          # build/AMDZenPM.kext, build/AMDZenSMC.kext, build/AMDZenHV.kext (ad-hoc signed)
make check    # offline KernelCollection link check (tools/linkcheck.sh) + no-SSE check for AMDZenSMC
make test     # host unit tests under ASan/UBSan (use BUILD=/tmp/amdzen_tests on noexec volumes)
make release  # package build/AMDZen-<version>.zip for GitHub Releases
```

| Path | Contents |
|---|---|
| `AMDZenPM/` | Power management, CPPC/PCC, CC6 idle hook, sensors, user client |
| `AMDZenSMC/` | VirtualSMC sensor plugin (vendored SDK headers in `third_party/`, BSD-3-Clause) |
| `AMDZenHV/` | Native AMD-V (SVM) + NPT + VMCS↔VMCB `Hypervisor.framework` backend |
| `install.sh` | Interactive OpenCore installer / updater CLI (fetches prebuilt GitHub Releases) |
| `tests/` | Host unit & integration test suites (ASan + UBSan) |
| `tools/` | `linkcheck.sh` offline linker check and `idlebench.sh` CC6 benchmark |
| `docs/research/` | Register references, native policy notes, and AMD SVM Hypervisor ABI research |

### Optional AMDZenPM build for the auxiliary kernel collection

On machines with CPPC MSRs, use `make check-auxkc` to build and check
`build/auxkc/AMDZenPM.kext`. This target only builds files. The normal
OpenCore build and release archive keep ACPI PCC and idle support.

Some macOS builds list `_gIOACPIHardwareIDKey` in the boot collection but
cannot bind it when linking an auxiliary kernel collection (AuxKC). This
profile omits ACPI PCC and `_CST` discovery, removes the IOACPIFamily
dependency and `OSBundleRequired` from the generated plist, and defaults
to the OS idle handler. It blocks control if CPPC MSRs are unavailable or
the CPUs disagree on the nominal or lowest performance level.

The default auxiliary build starts with the governor set to `none`.
Check `CPUInfo` in `ioreg -r -c AMDZenPM -l -w0` for the CPPC range.
To start in active mode with a ceiling, build with
`make check-auxkc CPPC_MAX_PERF=<level>`. Use a positive integer in the
CPU's CPPC performance scale (1–255). A value below the hardware minimum
blocks control. The driver leaves the minimum override unset, so firmware
can still reduce performance at idle. Boot arguments retain precedence.

For a nominal frequency in MHz, estimate the level with
`floor(target MHz × CPPCNominal / nominal MHz)`. The request is a performance
limit. Actual MHz can vary. In the `Sensors` dictionary, each `CPPCReadback`
entry reports one logical CPU's sampled request. Bit 16 indicates a valid
read with CPPC enabled. Bits 15–8 contain the minimum and bits 7–0 the
maximum. Zero indicates a disabled or unavailable reading.

## Support

I work on this in my free time and test on my own hardware. If the kexts are
useful to you, you can support the project on Ko-fi:
<https://ko-fi.com/dinovn>
