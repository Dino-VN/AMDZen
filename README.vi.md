# AMDZen

[English](README.md) · [Bản phát hành](https://github.com/Dino-VN/AMDZen/releases)

[![Ủng hộ trên Ko-fi](https://img.shields.io/badge/Ko--fi-%E1%BB%A6ng%20h%E1%BB%99%20d%E1%BB%B1%20%C3%A1n-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/dinovn)

**Đến nhanh:** [Yêu cầu](#yêu-cầu) · [Những gì hoạt động](#những-gì-hoạt-động) · [Cài đặt](#cài-đặt) · [Kiểm tra](#kiểm-tra-kext-đã-nạp) · [Cấu hình](#cấu-hình) · [Giám sát](#giám-sát-và-điều-khiển) · [Khóa SMC](#khóa-smc-amdzensmckext) · [CC6 idle](#móc-nghỉ-sâu-cc6) · [Hypervisor](#ảo-hóa-amd-v-svm-amdzenhvkext) · [Build](#build-từ-mã-nguồn) · [Ủng hộ](#ủng-hộ)

Bộ kernel extension gốc cho macOS (x86_64, macOS 11 đến 26) trên CPU AMD Zen
(họ 17h, 18h Hygon, 19h và 1Ah) dùng OpenCore: quản lý điện năng & xung nhịp
trong nhân, cảm biến phần cứng, tích hợp VirtualSMC và ảo hóa phần cứng AMD-V
(SVM) cho `Hypervisor.framework`.

Dự án cung cấp ba kext:

| Kext | Chức năng | Phụ thuộc |
|---|---|---|
| `AMDZenPM.kext` | Quản lý điện năng/xung nhịp trong nhân (ACPI PCC CPPC, MSR CPPC, P-state cũ, nghỉ sâu CC6) và đọc cảm biến Tctl/Tdie/RAPL/SVI2 | không có |
| `AMDZenSMC.kext` | Plugin VirtualSMC xuất nhiệt độ, công suất, điện áp và dòng điện từ AMDZenPM thành khóa SMC chuẩn | Lilu, VirtualSMC, AMDZenPM |
| `AMDZenHV.kext` | Backend ảo hóa AMD-V (SVM) + NPT 4 tầng cho `Hypervisor.framework` toàn hệ thống (`kern.hv_support=1`) | không có |

## Yêu cầu

- **macOS 11 Big Sur đến macOS 26 Tahoe** (Darwin 20–25, x86_64).
- **OpenCore** trên CPU AMD Zen (họ `17h`, `18h`, `19h`, `1Ah`).
- Với `AMDZenHV.kext`: bật **SVM Mode** trong BIOS. Không cần thêm boot-arg nào.
- Với `AMDZenSMC.kext`: cần [Lilu](https://github.com/acidanthera/Lilu/releases) và
  [VirtualSMC](https://github.com/acidanthera/VirtualSMC/releases).
- **Không dùng chung kext quản lý nguồn AMD khác:** xóa hoặc tắt
  `AMDRyzenCPUPowerManagement.kext` và `SMCAMDProcessor.kext` (và không nạp
  `SMCProcessor.kext` của Intel).

## Những gì hoạt động

Đã kiểm chứng trực tiếp trên phần cứng **Ryzen 7 5700X** (Zen 3, Vermeer) chạy **macOS 26.7.3 (25G342)** với OpenCore.

### Quản lý điện năng & cảm biến (`AMDZenPM` / `AMDZenSMC`)

| Tính năng | Tham chiếu Linux | Thanh ghi | Trạng thái |
|---|---|---|---|
| Nhiệt độ Tctl / Tdie / từng CCD | `k10temp` | SMN `0x59800`, CCD `+0x154 / 0x300 / 0x308 / 0x1F0` | Hoạt động |
| Năng lượng & công suất gói / từng nhân | `rapl`, `amd_energy` | MSR `C001_0299 / 029A / 029B` | Hoạt động |
| Điện áp Vcore / VSoC / dòng điện (SVI2) | `zenpower` | SMN `0x5A00C / 0x5A010 / 0x5A014 / 0x6F038` | Hoạt động |
| Tần số thực, tải, IPC | `aperfmperf`, turbostat | `APERF / MPERF / TSC / IRPERF` | Hoạt động |
| CPPC tự chủ + EPP (ACPI PCC) | `amd-pstate` (PCC) | Bộ nhớ dùng chung `_CPC` / PCCT, tín hiệu gốc macOS | Hoạt động |
| CPPC + EPP (MSR) | `amd-pstate` (MSR) | MSR `C001_02B0..02B4` | Hoạt động |
| Governor P-state cũ | `acpi-cpufreq` | MSR `C001_0061..006B` (`schedutil` / `ondemand` / `conservative`) | Hoạt động |
| Nghỉ sâu CC6 | `acpi_idle` | `CStateAddr + k`, MWAIT C1 / CC6 (87,5% CC6 idle trên 5700X) | Hoạt động (sleep/wake chưa kiểm chứng) |
| Khóa VirtualSMC (`AMDZenSMC`) | — | `TC0D`, `TC0P`, `TCXc`, `TC0c..TC7c`, `PCPT`, `PCPC`, `VC0C`, `VCSC`, `IC0C` | Hoạt động |
| Cảm biến SVI3 (Zen 4 / Zen 5) | — | Chưa có tài liệu công khai | Chưa hỗ trợ |

### Ảo hóa gốc (`AMDZenHV`)

| Tính năng | Trạng thái | Ghi chú |
|---|---|---|
| `kern.hv_support=1` (`Hypervisor.framework`) | Hoạt động | Backend AMD-V (SVM) + NPT 4 tầng + dịch VMX/VMCS ↔ SVM/VMCB toàn hệ thống |
| Android Studio AVD / QEMU HVF | Hoạt động | Đã test boot hoàn chỉnh Android 17 QPR2 (`Pixel 10 Pro`, 16KB page, Play Store) ở tốc độ CPU gần native |
| Đa nhân SMP, IPI đích đơn nhân (`_cpu_interrupt`), VMCB clean bits | Hoạt động | 0 `VMEXIT_INVALID`, khởi chạy & tắt VM an toàn |
| Chỉ dùng Apple KPI công khai | Hoạt động | Không phụ thuộc `com.apple.kpi.private` hay Lilu |

Chi tiết thanh ghi và tài liệu kỹ thuật nằm trong [`docs/research/`](docs/research/).

## Cài đặt

Trước khi bắt đầu, hãy giữ sẵn một bản EFI khởi động được trên USB dự phòng.

### Script cài đặt tự động (khuyến nghị)

Chạy 1 lệnh duy nhất trong Terminal — script sẽ tải bản build sẵn (`.zip`) từ
[Bản phát hành GitHub](https://github.com/Dino-VN/AMDZen/releases/latest),
hiển thị toàn bộ kế hoạch thay đổi trước khi ghi và cài/cập nhật hộ vào EFI
OpenCore (không cần Xcode hay Python):

```sh
curl -fsSL https://raw.githubusercontent.com/Dino-VN/AMDZen/main/install.sh | bash
```

Script sẽ làm hộ bạn:

1. tự nhận diện phân vùng EFI mà OpenCore vừa khởi động (hoặc cho chọn thủ công / nhập đường dẫn);
2. cho tick chọn kext muốn cài hoặc cập nhật (`AMDZenPM.kext`, `AMDZenSMC.kext`, `AMDZenHV.kext`);
3. kiểm tra `Misc → Security → Vault` trước khi sửa `config.plist`;
4. hiển thị **Kế hoạch cài đặt (Install Plan)** chi tiết và hỏi xác nhận trước khi thực hiện;
5. sao lưu `config.plist` cùng các kext cũ vào `~/Desktop/AMDZen-backup-<ngày>/`;
6. chép kext vào `EFI/OC/Kexts`, sắp xếp đúng thứ tự trong `Kernel → Add`, cảnh báo/tắt kext xung đột (`AMDRyzenCPUPowerManagement.kext`, `SMCAMDProcessor.kext`) và kiểm tra tính hợp lệ bằng `plutil -lint`.

Các cờ tùy chọn (khi chạy `./install.sh` hoặc `curl ... | bash -s -- <cờ>`):
`--dry-run` xem trước không ghi, `--force` cài lại dù trùng phiên bản,
`--version v0.0.5` chọn bản phát hành cụ thể, `--efi /Volumes/EFI` chỉ định sẵn EFI,
`--status` xem trạng thái kext đang nạp.

### Cài đặt thủ công

Tải `AMDZen-<version>.zip` từ [Bản phát hành](https://github.com/Dino-VN/AMDZen/releases).

1. Mount phân vùng EFI OpenCore:

   ```sh
   diskutil list
   sudo diskutil mount disk0s1
   ```

2. Xóa hoặc tắt các kext xung đột (`AMDRyzenCPUPowerManagement.kext`,
   `SMCAMDProcessor.kext`, `SMCProcessor.kext`) trong `EFI/OC/Kexts` và
   `config.plist → Kernel → Add`.

3. Chép các kext cần dùng (`AMDZenPM.kext`, `AMDZenSMC.kext`, `AMDZenHV.kext`)
   vào `EFI/OC/Kexts`.

4. Thêm vào `Kernel → Add` theo đúng thứ tự sau:

   | # | BundlePath | ExecutablePath | MinKernel | Ghi chú |
   |---|---|---|---|---|
   | 1 | `Lilu.kext` | `Contents/MacOS/Lilu` | | Chỉ cần nếu dùng `AMDZenSMC.kext` |
   | 2 | `VirtualSMC.kext` | `Contents/MacOS/VirtualSMC` | | Chỉ cần nếu dùng `AMDZenSMC.kext` |
   | 3 | `AMDZenPM.kext` | `Contents/MacOS/AMDZenPM` | `20.0.0` | Không cần Lilu |
   | 4 | `AMDZenSMC.kext` | `Contents/MacOS/AMDZenSMC` | `20.0.0` | Phải nạp sau `VirtualSMC` và `AMDZenPM` |
   | 5 | `AMDZenHV.kext` | `Contents/MacOS/AMDZenHV` | `20.0.0` | Độc lập; không cần Lilu và không cần boot-arg |

   Với mỗi mục: `PlistPath` = `Contents/Info.plist`, `Arch` = `x86_64`, `Enabled` = `true`.

5. Lưu lại, unmount EFI và khởi động lại máy.

### Kiểm tra kext đã nạp

```sh
kmutil showloaded --list-only | grep AMDZen
sysctl kern.hv_support kern.amdzenhv
sysctl kern.amdzen.governor kern.amdzen.profile kern.amdzen.idle_mode
ioreg -l -w0 -c AMDZenPM | grep -A30 '"Sensors"'
```

Kết quả mong đợi:
- `AMDZenPM`: `kern.amdzen.governor` báo `active` (CPPC) hoặc `schedutil` (legacy), `Sensors` hiện nhiệt độ/công suất thực.
- `AMDZenSMC`: `ioreg -l -w0 -c AMDZenSMC` báo `Status = "active"` cùng danh sách `SMCKeys`.
- `AMDZenHV`: `kern.hv_support: 1` và `kern.amdzenhv.status: active` (`vmexits_invalid: 0`).

| Hiện tượng | Cách xử lý |
|---|---|
| `AMDZenPM` báo `block_reason = conflict` | Tắt `AMDRyzenCPUPowerManagement.kext` và `SMCAMDProcessor.kext` trong `config.plist` |
| `AMDZenHV` báo `svm-disabled-in-bios` | Bật **SVM Mode** (AMD-V) trong BIOS mainboard |
| Cần tắt nhanh kext lúc khởi động | Thêm `-amdzenoff` (PM), `-amdzensmcoff` (SMC), `-amdzenhvoff` (HV) hoặc `amdzen.idle=0` (CC6) vào boot-args |

## Cấu hình

Thứ tự ưu tiên của `AMDZenPM`: boot-arg → khóa trong `Info.plist → IOKitPersonalities` → mặc định.

| Boot-arg | Ý nghĩa |
|---|---|
| `-amdzenoff` | Không nạp `AMDZenPM` |
| `-amdzensmcoff` | Không khởi chạy `AMDZenSMC` |
| `-amdzenhvoff` | Công tắc tắt khẩn cấp: không nạp `AMDZenHV` |
| `-amdzenro` | Chỉ giám sát `AMDZenPM`, chặn mọi thao tác ghi điều khiển (kể cả PCC) |
| `-amdzennocppc` | Tắt CPPC, dùng backend P-state cũ |
| `amdzen.gov=<tên>` | `performance`, `powersave`, `schedutil`, `ondemand`, `conservative`, `userspace`, `active` (CPPC), `none` hoặc `auto` |
| `amdzen.boost=0\|1` | Ép tắt/bật CPB boost (mặc định giữ nguyên thiết lập BIOS) |
| `amdzen.epp=0..255` | Giá trị EPP cho chế độ `active` (mặc định theo profile CPU) |
| `amdzen.profile=<tên>` | Profile CPU: `auto` (mặc định), `desktop`, `mobile-perf`, `mobile-eco`, `workstation` |
| `amdzen.ac=-1\|0\|1` | Ghi đè nguồn AC (`-1` tự động từ macOS, `0` pin, `1` nguồn AC) |
| `amdzen.lpm=-1\|0\|1` | Ghi đè Chế độ Nguồn điện Thấp (`-1` tự động, `0` tắt, `1` bật) |
| `amdzen.thermal=0..3` | Nguồn giới hạn nhiệt: `0` tắt, `1` cảnh báo macOS, `2` `Tdie` thực, `3` tự động (mặc định) |
| `amdzen.tjmax=<°C>` | Đặt ngưỡng `TjMax` tùy chỉnh theo °C (`50..115`; mặc định theo từng dòng CPU) |
| `amdzen.period=<ms>` | Chu kỳ lấy mẫu governor cũ (mặc định `40`) |
| `amdzen.force=1` | Giành quyền điều khiển dù có kext xung đột |
| `amdzen.smn=1` | Vẫn đọc SMN khi có kext xung đột (có rủi ro) |
| `amdzen.pstatewrite=1` | Cho phép chỉnh bảng P-state (FID/DID/VID) qua user client |
| `amdzen.idle=auto\|0\|1\|2\|3` | Móc nghỉ CC6: `auto` (mặc định), `0` tắt, `1` HLT, `2` MWAIT C1, `3` CC6 + MWAIT C1 |

## Giám sát và điều khiển

```sh
sysctl kern.amdzen                              # xem toàn bộ thông số AMDZenPM
sudo sysctl kern.amdzen.governor=ondemand
sudo sysctl kern.amdzen.boost=0                 # -1 = quay về thiết lập BIOS
sudo sysctl kern.amdzen.limit_slow=1            # giới hạn P-state thấp nhất
sudo sysctl kern.amdzen.idle_mode=2             # 0/1 HLT, 2 MWAIT C1, 3 CC6 (-1 = tắt)
sudo sysctl kern.amdzen.idle_threshold_us=500   # ngưỡng thời gian idle để vào CC6
sysctl kern.hv_support kern.amdzenhv            # trạng thái AMDZenHV và bộ đếm VM-exit
ioreg -l -w0 -c AMDZenPM | grep -A40 '"Sensors"'
/usr/bin/log show --last boot --predicate 'eventMessage CONTAINS "AMDZen"'
```

## Khóa SMC (`AMDZenSMC.kext`)

`AMDZenSMC.kext` là plugin cho VirtualSMC giúp iStat Menus, Stats và HWMonitorSMC2 hiển thị cảm biến AMD giống máy Mac thật:

| Khóa | Kiểu | Giá trị | Điều kiện xuất |
|---|---|---|---|
| `TC0D` | `sp78` | Tdie (mục "CPU" mặc định của Stats) | Đọc được Tctl |
| `TC0P`, `TC0p` | `sp78` | Tctl | Đọc được Tctl |
| `TCXc` | `sp78` | CCD nóng nhất (Tccd), fallback Tctl | Đọc được Tctl |
| `TC0c`..`TC7c` | `sp78` | Nhiệt độ từng nhân | CPU 1 CCD (≤ 8 nhân) |
| `PCPT`, `PCPR` | `sp96` | Công suất gói CPU (RAPL) | Đọc được RAPL |
| `PCPC`, `PC0C` | `sp96` | Tổng công suất các nhân | Đọc được năng lượng từng nhân |
| `VC0C` | `sp3c` | Vcore (SVI2), fallback VID cao nhất | SVI2 hoặc `C001_0293` |
| `VCSC` | `flt` | VSoC (SVI2) | SVI2 khác 0 |
| `IC0C` | `flt` | Ước lượng dòng điện nhân (SVI2) | SVI2 khác 0 |

## Móc nghỉ sâu CC6

Khi không có kext quản lý điện năng, macOS chỉ đưa CPU AMD vào trạng thái nghỉ nông CC1 (`sti; hlt`). `AMDZenPM` đăng ký hàm idle riêng qua `pmKextRegister` để nhân rảnh đi vào trạng thái cắt điện **CC6**:

- Đọc cổng `CStateAddr + k` (từ MSR `C001_0073` và ACPI `_CST` / `C001_0296`) khi ngắt đang che, tương tự `acpi_idle` của Linux.
- Tự chọn CC6 khi thời gian nghỉ dự đoán ≥ `kern.amdzen.idle_threshold_us` (mặc định `100 µs` trên desktop; so sánh bằng `sudo sh tools/idlebench.sh`), ngược lại dùng MWAIT C1 hoặc HLT.
- Nếu gặp treo khi khởi động hoặc sau sleep, tắt hook bằng boot-arg `amdzen.idle=0`.

## Ảo hóa AMD-V / SVM (`AMDZenHV.kext`)

`AMDZenHV.kext` kích hoạt `Hypervisor.framework` (`kern.hv_support=1`) toàn hệ thống trên CPU AMD Zen để chạy máy ảo tăng tốc phần cứng (Android Studio AVD / QEMU HVF, UTM, v.v.):

- **Không cần boot-arg:** chỉ cần bật **SVM Mode** trong BIOS, cài `AMDZenHV.kext` qua `install.sh` hoặc OpenCore `Kernel → Add` rồi khởi động lại.
- **Tắt khẩn cấp:** thêm `-amdzenhvoff` vào `boot-args` nếu cần tắt kext hoàn toàn.
- **Kiến trúc:** đăng ký `hv_task_trap` / `hv_thread_trap` / `hv_callbacks` qua KASLR, bảng trang lồng 4 tầng (NPT), dịch VMX/VMCS ↔ SVM/VMCB, VMCB clean bits chuẩn AMD APM §15.15.3, IPI đơn nhân `_cpu_interrupt`, đường nóng NPT không khóa và đếm tham chiếu vòng đời VM/vCPU an toàn.
- Chi tiết kỹ thuật & ABI macOS 26.7.3: [`docs/research/amd-svm-hv.md`](docs/research/amd-svm-hv.md).

## Build từ mã nguồn

Yêu cầu Xcode (macOS SDK) và clang; không cần Xcode project.

```sh
make          # build/AMDZenPM.kext, build/AMDZenSMC.kext, build/AMDZenHV.kext (ký ad-hoc)
make check    # kiểm tra liên kết offline với KernelCollections + kiểm tra không dùng SSE cho AMDZenSMC
make test     # chạy unit test trên host với ASan/UBSan (thêm BUILD=/tmp/amdzen_tests nếu ổ noexec)
make release  # đóng gói build/AMDZen-<version>.zip cho GitHub Releases
```

## Ủng hộ

Mình phát triển dự án này trong thời gian rảnh và tự test trên phần cứng thật.
Nếu các kext hữu ích với bạn, bạn có thể ủng hộ dự án qua Ko-fi:
<https://ko-fi.com/dinovn>
