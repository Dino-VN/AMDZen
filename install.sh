#!/usr/bin/env bash
#
# AMDZen Interactive Installer / Updater CLI (macOS x86_64)
#
# One-line usage (fetches prebuilt .kext bundles from GitHub Releases):
#   curl -fsSL https://raw.githubusercontent.com/Dino-VN/AMDZen/main/install.sh | bash
#
# Optional CLI flags:
#   --version <tag>   Fetch a specific release tag (default: latest)
#   --oc-dir <path>   Use a specific OpenCore directory (e.g. /Volumes/EFI/EFI/OC)
#   --status          Print live kext / HV status and exit
#   -h, --help        Show help
#
set -euo pipefail

REPO="${AMDZEN_REPO:-Dino-VN/AMDZen}"
API_BASE="https://api.github.com/repos/${REPO}"
REQUESTED_VERSION=""
PRESET_OC_DIR=""
ACTION=""

# ---- ANSI Styling ----
if [[ -t 1 ]] || [[ -w /dev/tty ]]; then
    BOLD=$'\033[1m'
    DIM=$'\033[2m'
    RED=$'\033[31m'
    GREEN=$'\033[32m'
    YELLOW=$'\033[33m'
    BLUE=$'\033[34m'
    CYAN=$'\033[36m'
    RESET=$'\033[0m'
else
    BOLD="" DIM="" RED="" GREEN="" YELLOW="" BLUE="" CYAN="" RESET=""
fi

info()  { printf '%s[INFO]%s %s\n'  "$CYAN"   "$RESET" "$*"; }
ok()    { printf '%s[OK]%s   %s\n'  "$GREEN"  "$RESET" "$*"; }
warn()  { printf '%s[WARN]%s %s\n'  "$YELLOW" "$RESET" "$*"; }
err()   { printf '%s[ERR]%s  %s\n'  "$RED"    "$RESET" "$*" >&2; }

# ---- Cleanup State ----
TMP_DIR=""
MOUNTED_EFI_DEV=""

cleanup() {
    if [[ -n "$MOUNTED_EFI_DEV" ]]; then
        info "Unmounting EFI (${MOUNTED_EFI_DEV})..."
        diskutil unmount "$MOUNTED_EFI_DEV" >/dev/null 2>&1 || sudo diskutil unmount "$MOUNTED_EFI_DEV" >/dev/null 2>&1 || true
        MOUNTED_EFI_DEV=""
    fi
    if [[ -n "$TMP_DIR" && -d "$TMP_DIR" ]]; then
        rm -rf "$TMP_DIR"
    fi
}
trap cleanup EXIT

# ---- TTY-Safe Prompting (works with `curl ... | bash`) ----
prompt_read() {
    local __var="$1"
    local __msg="$2"
    local __def="${3:-}"
    local __ans=""
    if [[ -t 0 ]]; then
        read -r -p "$__msg" __ans || true
    elif [[ -r /dev/tty ]]; then
        read -r -p "$__msg" __ans </dev/tty || true
    else
        __ans="$__def"
    fi
    [[ -z "$__ans" ]] && __ans="$__def"
    printf -v "$__var" '%s' "$__ans"
}

prompt_yn() {
    local msg="$1"
    local def="${2:-y}"
    local hint="[Y/n]"
    [[ "$def" == "n" ]] && hint="[y/N]"
    local ans=""
    prompt_read ans "${msg} ${hint}: " "$def"
    case "$ans" in
        [yY]|[yY][eE][sS]) return 0 ;;
        *) return 1 ;;
    esac
}

require_tools() {
    local missing=()
    for cmd in curl unzip python3 diskutil plutil; do
        command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
    done
    if (( ${#missing[@]} > 0 )); then
        err "Missing required macOS tool(s): ${missing[*]}"
        exit 1
    fi
}

# ---- System & Status Helpers ----
loaded_kext_version() {
    local bid="$1"
    local line=""
    if command -v kmutil >/dev/null 2>&1; then
        line="$(kmutil showloaded --list-only 2>/dev/null | grep -F "$bid" | head -n 1 || true)"
    else
        line="$(kextstat -b "$bid" 2>/dev/null | grep -F "$bid" | head -n 1 || true)"
    fi
    if [[ -n "$line" ]]; then
        echo "$line" | sed -n 's/.*(\([^)]*\)).*/\1/p'
    fi
}

print_banner() {
    local cpu macos hv_sup hv_st pm_ver smc_ver hv_ver
    cpu="$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo 'Unknown CPU')"
    macos="$(sw_vers -productVersion 2>/dev/null || echo 'Unknown macOS')"
    hv_sup="$(sysctl -n kern.hv_support 2>/dev/null || echo '0')"
    hv_st="$(sysctl -n kern.amdzenhv.status 2>/dev/null || echo 'unloaded')"
    pm_ver="$(loaded_kext_version com.dinovn.AMDZenPM)"
    smc_ver="$(loaded_kext_version com.dinovn.AMDZenSMC)"
    hv_ver="$(loaded_kext_version com.dinovn.AMDZenHV)"

    printf '\n%s============================================================%s\n' "$BOLD$CYAN" "$RESET"
    printf '%s  AMDZen Interactive Installer & Updater%s  (%s)\n' "$BOLD" "$RESET" "$REPO"
    printf '%s============================================================%s\n' "$BOLD$CYAN" "$RESET"
    printf '  CPU       : %s\n' "$cpu"
    printf '  macOS     : %s (%s)\n' "$macos" "$(uname -m)"
    if [[ -n "$pm_ver" ]]; then
        printf '  AMDZenPM  : %sloaded v%s%s\n' "$GREEN" "$pm_ver" "$RESET"
    else
        printf '  AMDZenPM  : %snot loaded%s\n' "$DIM" "$RESET"
    fi
    if [[ -n "$smc_ver" ]]; then
        printf '  AMDZenSMC : %sloaded v%s%s\n' "$GREEN" "$smc_ver" "$RESET"
    else
        printf '  AMDZenSMC : %snot loaded%s\n' "$DIM" "$RESET"
    fi
    if [[ -n "$hv_ver" ]]; then
        printf '  AMDZenHV  : %sloaded v%s%s (status=%s, kern.hv_support=%s)\n' "$GREEN" "$hv_ver" "$RESET" "$hv_st" "$hv_sup"
    else
        printf '  AMDZenHV  : %snot loaded%s (kern.hv_support=%s)\n' "$DIM" "$RESET" "$hv_sup"
    fi
    printf '%s------------------------------------------------------------%s\n' "$DIM" "$RESET"
}

show_detailed_status() {
    print_banner
    echo ""
    if sysctl kern.amdzen >/dev/null 2>&1; then
        printf '%sAMDZenPM sysctl:%s\n' "$BOLD" "$RESET"
        sysctl kern.amdzen.governor kern.amdzen.profile kern.amdzen.boost kern.amdzen.idle_mode 2>/dev/null || true
    fi
    if sysctl kern.amdzenhv >/dev/null 2>&1; then
        printf '\n%sAMDZenHV sysctl:%s\n' "$BOLD" "$RESET"
        sysctl kern.hv_support kern.amdzenhv 2>/dev/null || true
    fi
}

# ---- GitHub Releases Download (Prebuilt .zip only) ----
RELEASE_TAG=""
RELEASE_ASSET_NAME=""
RELEASE_ASSET_URL=""
EXTRACTED_DIR=""

fetch_release_zips() {
    local api_url="${API_BASE}/releases/latest"
    if [[ -n "$REQUESTED_VERSION" ]]; then
        api_url="${API_BASE}/releases/tags/${REQUESTED_VERSION}"
    fi

    info "Fetching release metadata from GitHub (${REPO})..."
    local json=""
    if ! json="$(curl -fsSL -H 'Accept: application/vnd.github+json' "$api_url")"; then
        err "Failed to query GitHub Releases at ${api_url}"
        return 1
    fi

    local parsed=""
    if ! parsed="$(python3 -c '
import json, sys
data = json.load(sys.stdin)
tag = data.get("tag_name", "")
assets = data.get("assets", [])
zips = [a for a in assets if a.get("name", "").endswith(".zip")]
if not zips:
    sys.exit(2)
# Prefer AMDZen-*.zip if multiple zips exist
preferred = [a for a in zips if a["name"].startswith("AMDZen-") or a["name"].startswith("AMDZenPM-")]
pick = preferred[0] if preferred else zips[0]
print(tag)
print(pick["name"])
print(pick["browser_download_url"])
' <<< "$json")"; then
        err "No prebuilt .zip asset found in GitHub Release (${api_url})."
        return 1
    fi

    RELEASE_TAG="$(echo "$parsed" | sed -n '1p')"
    RELEASE_ASSET_NAME="$(echo "$parsed" | sed -n '2p')"
    RELEASE_ASSET_URL="$(echo "$parsed" | sed -n '3p')"

    ok "Found release ${BOLD}${RELEASE_TAG}${RESET} (${RELEASE_ASSET_NAME})"

    [[ -z "$TMP_DIR" ]] && TMP_DIR="$(mktemp -d /tmp/amdzen-install.XXXXXX)"
    local zip_path="${TMP_DIR}/${RELEASE_ASSET_NAME}"
    EXTRACTED_DIR="${TMP_DIR}/extracted"
    rm -rf "$EXTRACTED_DIR"
    mkdir -p "$EXTRACTED_DIR"

    info "Downloading ${RELEASE_ASSET_URL}..."
    if ! curl -fL --progress-bar "$RELEASE_ASSET_URL" -o "$zip_path"; then
        err "Download failed."
        return 1
    fi

    info "Extracting ${RELEASE_ASSET_NAME}..."
    unzip -q -o "$zip_path" -d "$EXTRACTED_DIR"
    return 0
}

# ---- OpenCore EFI Selection & Mounting ----
SELECTED_OC_DIR=""

select_opencore_dir() {
    if [[ -n "$PRESET_OC_DIR" ]]; then
        if [[ ! -f "${PRESET_OC_DIR}/config.plist" ]]; then
            err "OpenCore config.plist not found at: ${PRESET_OC_DIR}/config.plist"
            return 1
        fi
        SELECTED_OC_DIR="$PRESET_OC_DIR"
        return 0
    fi

    local efi_list=""
    efi_list="$(python3 - << 'PY'
import plistlib, subprocess, sys
out = subprocess.check_output(["diskutil", "list", "-plist"])
pl = plistlib.loads(out)
found = []
for disk in pl.get("AllDisksAndPartitions", []):
    for part in disk.get("Partitions", []):
        ct = part.get("Content", "")
        if ct in ("EFI", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"):
            dev = part.get("DeviceIdentifier", "")
            sz = part.get("Size", 0)
            mp = part.get("MountPoint", "")
            vol = part.get("VolumeName", "EFI")
            found.append((dev, vol, sz // (1024 * 1024), mp))
for idx, (dev, vol, mb, mp) in enumerate(found, 1):
    mp_str = f"mounted at {mp}" if mp else "unmounted"
    print(f"{idx}|{dev}|{vol}|{mb}MB|{mp}|{mp_str}")
PY
)"

    printf '\n%sSelect OpenCore EFI target:%s\n' "$BOLD" "$RESET"
    local devs=() mps=()
    local i=0
    while IFS='|' read -r idx dev vol sz mp mp_str; do
        [[ -z "$dev" ]] && continue
        i=$((i + 1))
        devs+=("$dev")
        mps+=("$mp")
        printf '  %s%d)%s /dev/%s (%s, %s, %s)\n' "$CYAN" "$i" "$RESET" "$dev" "$vol" "$sz" "$mp_str"
    done <<< "$efi_list"
    printf '  %sc)%s Enter custom EFI/OC directory path\n' "$CYAN" "$RESET"

    local choice=""
    local def="1"
    (( i == 0 )) && def="c"
    prompt_read choice "Choose target [${def}]: " "$def"

    if [[ "$choice" == "c" || "$choice" == "C" ]]; then
        local custom=""
        prompt_read custom "Path to EFI/OC directory: " ""
        if [[ -z "$custom" || ! -f "${custom}/config.plist" ]]; then
            err "config.plist not found in '${custom}'"
            return 1
        fi
        SELECTED_OC_DIR="$custom"
        return 0
    fi

    if ! [[ "$choice" =~ ^[0-9]+$ ]] || (( choice < 1 || choice > i )); then
        err "Invalid selection."
        return 1
    fi

    local chosen_dev="${devs[$((choice - 1))]}"
    local chosen_mp="${mps[$((choice - 1))]}"

    if [[ -z "$chosen_mp" ]]; then
        info "Mounting /dev/${chosen_dev} (requires sudo)..."
        if ! sudo diskutil mount "$chosen_dev" >/dev/null; then
            err "Failed to mount /dev/${chosen_dev}"
            return 1
        fi
        MOUNTED_EFI_DEV="$chosen_dev"
        chosen_mp="$(python3 -c '
import plistlib, subprocess, sys
pl = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", sys.argv[1]]))
print(pl.get("MountPoint", ""))
' "$chosen_dev")"
    fi

    if [[ -z "$chosen_mp" || ! -f "${chosen_mp}/EFI/OC/config.plist" ]]; then
        err "OpenCore config.plist not found at ${chosen_mp}/EFI/OC/config.plist"
        return 1
    fi

    SELECTED_OC_DIR="${chosen_mp}/EFI/OC"
    ok "Using OpenCore directory: ${SELECTED_OC_DIR}"
    return 0
}

# ---- OpenCore config.plist Update Engine (Python plistlib) ----
update_opencore_plist() {
    local mode="$1" # install | uninstall
    local oc_dir="$2"
    shift 2
    local kexts=("$@")
    local cfg="${oc_dir}/config.plist"
    local ts
    ts="$(date +%Y%m%d-%H%M%S)"
    local backup="${oc_dir}/config.plist.amdzen.bak.${ts}"

    cp "$cfg" "$backup"
    ok "Backed up config.plist -> $(basename "$backup")"

    if ! python3 - "$mode" "$cfg" "${kexts[@]}" << 'PY'
import plistlib, sys

mode = sys.argv[1]
cfg_path = sys.argv[2]
selected = sys.argv[3:]

META = {
    "AMDZenPM.kext": {
        "BundlePath": "AMDZenPM.kext",
        "ExecutablePath": "Contents/MacOS/AMDZenPM",
        "PlistPath": "Contents/Info.plist",
        "Comment": "AMD Zen CPU power management and sensors (AMDZenPM)",
        "MinKernel": "20.0.0",
        "MaxKernel": "",
        "Arch": "x86_64",
        "Enabled": True,
    },
    "AMDZenSMC.kext": {
        "BundlePath": "AMDZenSMC.kext",
        "ExecutablePath": "Contents/MacOS/AMDZenSMC",
        "PlistPath": "Contents/Info.plist",
        "Comment": "VirtualSMC sensor plugin for AMDZenPM (AMDZenSMC)",
        "MinKernel": "20.0.0",
        "MaxKernel": "",
        "Arch": "x86_64",
        "Enabled": True,
    },
    "AMDZenHV.kext": {
        "BundlePath": "AMDZenHV.kext",
        "ExecutablePath": "Contents/MacOS/AMDZenHV",
        "PlistPath": "Contents/Info.plist",
        "Comment": "Native AMD-V (SVM) Hypervisor.framework backend (AMDZenHV)",
        "MinKernel": "20.0.0",
        "MaxKernel": "",
        "Arch": "x86_64",
        "Enabled": True,
    },
}

CONFLICTS = {
    "AMDRyzenCPUPowerManagement.kext",
    "SMCAMDProcessor.kext",
}

with open(cfg_path, "rb") as f:
    pl = plistlib.load(f)

kernel = pl.setdefault("Kernel", {})
add_list = kernel.setdefault("Add", [])

if mode == "uninstall":
    before = len(add_list)
    add_list[:] = [e for e in add_list if e.get("BundlePath") not in selected]
    removed = before - len(add_list)
    print(f"Removed {removed} Kernel->Add entry(ies) from config.plist")
else:
    # Remove any existing entries for selected kexts so we re-insert in clean load order
    existing_by_bp = {e.get("BundlePath"): e for e in add_list}
    add_list[:] = [e for e in add_list if e.get("BundlePath") not in selected]

    # Find safe insertion index: after Lilu.kext and VirtualSMC.kext if present
    insert_idx = len(add_list)
    anchor_idx = -1
    for i, e in enumerate(add_list):
        bp = e.get("BundlePath", "")
        if bp in ("Lilu.kext", "VirtualSMC.kext", "AMDZenPM.kext"):
            anchor_idx = i
    if anchor_idx >= 0:
        insert_idx = anchor_idx + 1

    # Maintain deterministic order: AMDZenPM -> AMDZenSMC -> AMDZenHV
    order = ["AMDZenPM.kext", "AMDZenSMC.kext", "AMDZenHV.kext"]
    ordered_sel = [k for k in order if k in selected] + [k for k in selected if k not in order]

    for k in ordered_sel:
        entry = dict(META.get(k, {
            "BundlePath": k,
            "ExecutablePath": f"Contents/MacOS/{k[:-5]}",
            "PlistPath": "Contents/Info.plist",
            "Comment": k,
            "MinKernel": "20.0.0",
            "MaxKernel": "",
            "Arch": "x86_64",
            "Enabled": True,
        }))
        # Preserve custom Comment/MinKernel if user already had an entry
        if k in existing_by_bp:
            old = existing_by_bp[k]
            if old.get("Comment"):
                entry["Comment"] = old["Comment"]
        add_list.insert(insert_idx, entry)
        insert_idx += 1

    # Warn about conflicting legacy AMD power kexts if installing AMDZenPM/SMC
    if "AMDZenPM.kext" in ordered_sel or "AMDZenSMC.kext" in ordered_sel:
        for e in add_list:
            if e.get("BundlePath") in CONFLICTS and e.get("Enabled", False):
                print(f"CONFLICT:{e.get('BundlePath')}")

    # Check if legacy -amdzenhvprobe boot-arg is present (no longer needed!)
    nvram_add = pl.get("NVRAM", {}).get("Add", {})
    apple_guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
    boot_args = nvram_add.get(apple_guid, {}).get("boot-args", "")
    if isinstance(boot_args, str) and "-amdzenhvprobe" in boot_args.split():
        print("LEGACY_PROBE_ARG")

with open(cfg_path, "wb") as f:
    plistlib.dump(pl, f, fmt=plistlib.FMT_XML, sort_keys=False)
PY
    then
        err "Failed to update config.plist; restoring backup."
        cp "$backup" "$cfg"
        return 1
    fi

    if ! plutil -lint "$cfg" >/dev/null 2>&1; then
        err "config.plist validation failed; restoring backup!"
        cp "$backup" "$cfg"
        return 1
    fi
    return 0
}

remove_legacy_probe_bootarg() {
    local cfg="$1"
    python3 - "$cfg" << 'PY'
import plistlib, sys
cfg = sys.argv[1]
with open(cfg, "rb") as f:
    pl = plistlib.load(f)
guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
nv = pl.get("NVRAM", {}).get("Add", {}).get(guid, {})
ba = nv.get("boot-args", "")
if isinstance(ba, str):
    parts = [p for p in ba.split() if p != "-amdzenhvprobe"]
    nv["boot-args"] = " ".join(parts)
    with open(cfg, "wb") as f:
        plistlib.dump(pl, f, fmt=plistlib.FMT_XML, sort_keys=False)
PY
    ok "Removed obsolete -amdzenhvprobe from boot-args (AMDZenHV activates automatically; -amdzenhvoff remains available as kill-switch)."
}

disable_conflicting_kexts() {
    local cfg="$1"
    python3 - "$cfg" << 'PY'
import plistlib, sys
cfg = sys.argv[1]
conflicts = {"AMDRyzenCPUPowerManagement.kext", "SMCAMDProcessor.kext"}
with open(cfg, "rb") as f:
    pl = plistlib.load(f)
for e in pl.get("Kernel", {}).get("Add", []):
    if e.get("BundlePath") in conflicts and e.get("Enabled", False):
        e["Enabled"] = False
with open(cfg, "wb") as f:
    plistlib.dump(pl, f, fmt=plistlib.FMT_XML, sort_keys=False)
PY
    ok "Disabled conflicting legacy AMD kext(s) in config.plist."
}

# ---- Install / Update Flow ----
do_install_update() {
    fetch_release_zips || return 1

    # Discover .kext bundles inside the downloaded release zip
    local avail_paths=() avail_names=() avail_vers=()
    while IFS= read -r kpath; do
        [[ -z "$kpath" ]] && continue
        local kname
        kname="$(basename "$kpath")"
        local kver=""
        kver="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "${kpath}/Contents/Info.plist" 2>/dev/null || echo "$RELEASE_TAG")"
        avail_paths+=("$kpath")
        avail_names+=("$kname")
        avail_vers+=("$kver")
    done < <(find "$EXTRACTED_DIR" -maxdepth 3 -name '*.kext' -type d | sort)

    if (( ${#avail_names[@]} == 0 )); then
        err "No .kext bundles found inside ${RELEASE_ASSET_NAME}."
        return 1
    fi

    # Interactive multi-select (default: all selected)
    local sel=()
    for (( idx=0; idx<${#avail_names[@]}; idx++ )); do
        sel+=(1)
    done

    while true; do
        printf '\n%sKexts available in release %s:%s\n' "$BOLD" "$RELEASE_TAG" "$RESET"
        for (( idx=0; idx<${#avail_names[@]}; idx++ )); do
            local mark="[ ]"
            (( sel[idx] == 1 )) && mark="${GREEN}[x]${RESET}"
            local kname="${avail_names[$idx]}"
            local kver="${avail_vers[$idx]}"
            local bid="com.dinovn.${kname%.kext}"
            local cur
            cur="$(loaded_kext_version "$bid")"
            local note="new"
            [[ -n "$cur" ]] && note="loaded: v${cur}"
            printf '  %s%d)%s %s %-16s v%-7s (%s)\n' "$CYAN" "$((idx+1))" "$RESET" "$mark" "$kname" "$kver" "$note"
        done
        printf '  %sToggle number (1-%d), "a" all, or press Enter to install selected:%s ' "$DIM" "${#avail_names[@]}" "$RESET"
        local ans=""
        prompt_read ans "" ""
        if [[ -z "$ans" ]]; then
            break
        elif [[ "$ans" == "a" || "$ans" == "A" ]]; then
            for (( idx=0; idx<${#avail_names[@]}; idx++ )); do sel[$idx]=1; done
        elif [[ "$ans" =~ ^[0-9]+$ ]] && (( ans >= 1 && ans <= ${#avail_names[@]} )); then
            local t=$((ans - 1))
            sel[$t]=$(( 1 - sel[t] ))
        fi
    done

    local chosen_paths=() chosen_names=()
    for (( idx=0; idx<${#avail_names[@]}; idx++ )); do
        if (( sel[idx] == 1 )); then
            chosen_paths+=("${avail_paths[$idx]}")
            chosen_names+=("${avail_names[$idx]}")
        fi
    done

    if (( ${#chosen_names[@]} == 0 )); then
        warn "No kexts selected."
        return 0
    fi

    select_opencore_dir || return 1
    local kexts_dir="${SELECTED_OC_DIR}/Kexts"
    mkdir -p "$kexts_dir"

    for (( idx=0; idx<${#chosen_names[@]}; idx++ )); do
        local src="${chosen_paths[$idx]}"
        local name="${chosen_names[$idx]}"
        local dst="${kexts_dir}/${name}"
        info "Installing ${name} -> ${dst}"
        rm -rf "$dst"
        cp -R "$src" "$dst"
        ok "Copied ${name}"
    done

    local py_out=""
    py_out="$(update_opencore_plist install "$SELECTED_OC_DIR" "${chosen_names[@]}")" || return 1
    ok "Updated ${SELECTED_OC_DIR}/config.plist (no boot-args required; -amdzenhvoff optional kill-switch)"

    if grep -q '^CONFLICT:' <<< "$py_out"; then
        local c_list
        c_list="$(grep '^CONFLICT:' <<< "$py_out" | cut -d: -f2 | tr '\n' ' ')"
        warn "Conflicting kext(s) enabled in config.plist: ${c_list}"
        if prompt_yn "Disable conflicting kext(s) automatically?" "y"; then
            disable_conflicting_kexts "${SELECTED_OC_DIR}/config.plist"
        fi
    fi

    if grep -q '^LEGACY_PROBE_ARG$' <<< "$py_out"; then
        warn "Found obsolete '-amdzenhvprobe' in boot-args (AMDZenHV no longer needs a probe boot flag)."
        if prompt_yn "Remove '-amdzenhvprobe' from boot-args?" "y"; then
            remove_legacy_probe_bootarg "${SELECTED_OC_DIR}/config.plist"
        fi
    fi

    printf '\n%s%sInstall/Update complete! Reboot macOS to load the updated kext(s).%s\n' "$BOLD" "$GREEN" "$RESET"
}

# ---- Uninstall Flow ----
do_uninstall() {
    select_opencore_dir || return 1
    local kexts_dir="${SELECTED_OC_DIR}/Kexts"
    local installed=()
    for k in AMDZenPM.kext AMDZenSMC.kext AMDZenHV.kext; do
        if [[ -d "${kexts_dir}/${k}" ]]; then
            installed+=("$k")
        fi
    done

    if (( ${#installed[@]} == 0 )); then
        warn "No AMDZen*.kext bundles found in ${kexts_dir}"
        if prompt_yn "Still clean any stale AMDZen* entries from config.plist?" "n"; then
            update_opencore_plist uninstall "$SELECTED_OC_DIR" AMDZenPM.kext AMDZenSMC.kext AMDZenHV.kext
            ok "Cleaned config.plist"
        fi
        return 0
    fi

    printf '\n%sInstalled AMDZen kexts in %s:%s\n' "$BOLD" "$kexts_dir" "$RESET"
    local idx=0
    for k in "${installed[@]}"; do
        idx=$((idx + 1))
        printf '  %s%d)%s %s\n' "$CYAN" "$idx" "$RESET" "$k"
    done
    printf '  %sa)%s Remove ALL of the above\n' "$CYAN" "$RESET"

    local ans=""
    prompt_read ans "Choose kext to remove (number or 'a', Enter to cancel): " ""
    [[ -z "$ans" ]] && return 0

    local to_remove=()
    if [[ "$ans" == "a" || "$ans" == "A" ]]; then
        to_remove=("${installed[@]}")
    elif [[ "$ans" =~ ^[0-9]+$ ]] && (( ans >= 1 && ans <= ${#installed[@]} )); then
        to_remove=("${installed[$((ans - 1))]}")
    else
        err "Invalid selection."
        return 1
    fi

    for k in "${to_remove[@]}"; do
        rm -rf "${kexts_dir}/${k}"
        ok "Removed ${kexts_dir}/${k}"
    done
    update_opencore_plist uninstall "$SELECTED_OC_DIR" "${to_remove[@]}"
    ok "Uninstall complete! Reboot macOS to finish."
}

# ---- CLI Arg Parsing ----
usage() {
    cat << EOF
AMDZen Interactive Installer & Updater (${REPO})

Usage:
  curl -fsSL https://raw.githubusercontent.com/${REPO}/main/install.sh | bash
  ./install.sh [options]

Options:
  --version <tag>   Fetch a specific GitHub Release tag (default: latest)
  --oc-dir <path>   Target OpenCore directory (e.g. /Volumes/EFI/EFI/OC)
  --status          Show live AMDZenPM / AMDZenSMC / AMDZenHV status
  -h, --help        Show this help message
EOF
}

while (( $# > 0 )); do
    case "$1" in
        --version) REQUESTED_VERSION="${2:-}"; shift 2 ;;
        --oc-dir)  PRESET_OC_DIR="${2:-}"; shift 2 ;;
        --status)  ACTION="status"; shift ;;
        -h|--help) usage; exit 0 ;;
        *)         err "Unknown option: $1"; usage; exit 1 ;;
    esac
done

require_tools

if [[ "$(uname -s)" != "Darwin" ]]; then
    err "AMDZen installer only runs on macOS."
    exit 1
fi

if [[ "$ACTION" == "status" ]]; then
    show_detailed_status
    exit 0
fi

# ---- Interactive Main Menu ----
while true; do
    print_banner
    printf '  %s1)%s Install / Update AMDZen kexts from GitHub Releases\n' "$CYAN" "$RESET"
    printf '  %s2)%s Uninstall AMDZen kexts from OpenCore EFI\n' "$CYAN" "$RESET"
    printf '  %s3)%s Show detailed live status\n' "$CYAN" "$RESET"
    printf '  %s0)%s Exit\n\n' "$CYAN" "$RESET"

    choice=""
    prompt_read choice "Select an option [1]: " "1"
    case "$choice" in
        1) do_install_update || true ;;
        2) do_uninstall || true ;;
        3) show_detailed_status ;;
        0|q|Q) exit 0 ;;
        *) warn "Invalid option: ${choice}" ;;
    esac
    echo ""
    prompt_read _ "Press Enter to continue..." ""
done
