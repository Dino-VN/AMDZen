#!/usr/bin/env bash
#
# AMDZen Interactive Installer / Updater CLI for OpenCore (macOS x86_64)
#
# One-line usage (fetches prebuilt .kext bundles from GitHub Releases):
#   curl -fsSL https://raw.githubusercontent.com/Dino-VN/AMDZen/main/install.sh | bash
#
# Uses only built-in macOS tools (bash, curl, unzip, diskutil, nvram,
# osascript JXA, PlistBuddy, plutil) — works without Xcode / Command Line Tools.
#
# Options:
#   --version <tag>   Fetch a specific GitHub Release tag (default: latest)
#   --efi <dir>       Use EFI root containing EFI/OC (e.g. /Volumes/EFI)
#   --oc-dir <path>   Use OpenCore directory directly (e.g. /Volumes/EFI/EFI/OC)
#   --dry-run         Show what would change without modifying EFI or config.plist
#   --force           Reinstall even if EFI already has the same version
#   --yes, -y         Apply changes without asking for confirmation
#   --status          Print live AMDZenPM / AMDZenSMC / AMDZenHV status and exit
#   -h, --help        Show help
#
set -euo pipefail

REPO="${AMDZEN_REPO:-Dino-VN/AMDZen}"
API_BASE="https://api.github.com/repos/${REPO}"
PB="/usr/libexec/PlistBuddy"

REQUESTED_VERSION=""
PRESET_OC_DIR=""
DRY_RUN=0
FORCE=0
ASSUME_YES=0
ACTION=""

# ---- ANSI Styling ----
if [[ -t 1 ]] || [[ -w /dev/tty ]]; then
    BOLD=$'\033[1m'
    DIM=$'\033[2m'
    RED=$'\033[31m'
    GREEN=$'\033[32m'
    YELLOW=$'\033[33m'
    CYAN=$'\033[36m'
    RESET=$'\033[0m'
else
    BOLD="" DIM="" RED="" GREEN="" YELLOW="" CYAN="" RESET=""
fi

info() { printf '%s==>%s %s\n'   "$BOLD$CYAN" "$RESET" "$*"; }
ok()   { printf '  %s✓%s %s\n'   "$GREEN"     "$RESET" "$*"; }
warn() { printf '  %s!%s %s\n'   "$YELLOW"    "$RESET" "$*"; }
err()  { printf '%serror:%s %s\n' "$RED"      "$RESET" "$*" >&2; }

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
    local def="${2:-n}"
    if (( ASSUME_YES == 1 )); then
        return 0
    fi
    local hint="[y/N]"
    [[ "$def" == "y" ]] && hint="[Y/n]"
    local ans=""
    prompt_read ans "${msg} ${hint} " "$def"
    case "$ans" in
        [yY]|[yY][eE][sS]|[cC]) return 0 ;;
        *) return 1 ;;
    esac
}

require_tools() {
    local missing=()
    for cmd in curl unzip diskutil osascript plutil; do
        command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
    done
    [[ -x "$PB" ]] || missing+=("PlistBuddy")
    if (( ${#missing[@]} > 0 )); then
        err "Missing required macOS tool(s): ${missing[*]}"
        exit 1
    fi
}

# ---- System & Kext Helpers ----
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

bundle_version() {
    local kpath="$1"
    if [[ -f "${kpath}/Contents/Info.plist" ]]; then
        "$PB" -c 'Print :CFBundleShortVersionString' "${kpath}/Contents/Info.plist" 2>/dev/null || \
        "$PB" -c 'Print :CFBundleVersion' "${kpath}/Contents/Info.plist" 2>/dev/null || true
    fi
}

ver_lt() {
    [[ "$1" == "$2" ]] && return 1
    [[ "$(printf '%s\n%s\n' "$1" "$2" | sort -t. -k1,1n -k2,2n -k3,3n -k4,4n | head -n 1)" == "$1" ]]
}

detect_booted_efi_dev() {
    local hd=""
    hd="$(nvram 4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:boot-path 2>/dev/null | \
        grep -oE 'HD\([0-9]+,(GPT|MBR),[^,]+,0x[0-9A-Fa-f]+,0x[0-9A-Fa-f]+\)' | head -n 1 || true)"
    [[ -z "$hd" ]] && return 1
    hd="${hd#HD(}"; hd="${hd%)}"
    local _p scheme sig start size
    IFS=, read -r _p scheme sig start size <<< "$hd"
    if [[ "$scheme" == "GPT" ]]; then
        local d inf
        for d in $(diskutil list | grep -oE 'disk[0-9]+s[0-9]+$'); do
            inf="$(diskutil info "$d" 2>/dev/null || true)"
            if grep -qi "Partition UUID: *${sig}" <<< "$inf"; then
                echo "$d"
                return 0
            fi
        done
    fi
    return 1
}

print_banner() {
    local cpu macos build hv_sup hv_st pm_ver smc_ver hv_ver
    cpu="$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo 'Unknown CPU')"
    macos="$(sw_vers -productVersion 2>/dev/null || echo 'Unknown macOS')"
    build="$(sw_vers -buildVersion 2>/dev/null || echo '')"
    hv_sup="$(sysctl -n kern.hv_support 2>/dev/null || echo '0')"
    hv_st="$(sysctl -n kern.amdzenhv.status 2>/dev/null || echo 'unloaded')"
    pm_ver="$(loaded_kext_version com.dinovn.AMDZenPM)"
    smc_ver="$(loaded_kext_version com.dinovn.AMDZenSMC)"
    hv_ver="$(loaded_kext_version com.dinovn.AMDZenHV)"

    printf '\n%s============================================================%s\n' "$BOLD$CYAN" "$RESET"
    printf '%s  AMDZen Interactive Installer & Updater%s  (%s)\n' "$BOLD" "$RESET" "$REPO"
    printf '%s============================================================%s\n' "$BOLD$CYAN" "$RESET"
    printf '  CPU       : %s\n' "$cpu"
    printf '  macOS     : %s (%s, %s)\n' "$macos" "$build" "$(uname -m)"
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
        sysctl kern.amdzen.governor kern.amdzen.profile kern.amdzen.boost kern.amdzen.idle_mode \
               kern.amdzen.cores_power_mw kern.amdzen.pkg_power_mw 2>/dev/null || true
    fi
    if sysctl kern.amdzenhv >/dev/null 2>&1; then
        printf '\n%sAMDZenHV sysctl:%s\n' "$BOLD" "$RESET"
        sysctl kern.hv_support kern.amdzenhv 2>/dev/null || true
    fi
}

# ---- GitHub Releases Download (Prebuilt .zip only, zero python) ----
RELEASE_TAG=""
RELEASE_ASSET_NAME=""
RELEASE_ASSET_URL=""
EXTRACTED_DIR=""

fetch_release_zip() {
    local api_url="${API_BASE}/releases/latest"
    if [[ -n "$REQUESTED_VERSION" ]]; then
        api_url="${API_BASE}/releases/tags/${REQUESTED_VERSION}"
    fi

    info "Fetching prebuilt release from GitHub (${REPO})..."
    [[ -z "$TMP_DIR" ]] && TMP_DIR="$(mktemp -d /tmp/amdzen-install.XXXXXX)"
    local json_file="${TMP_DIR}/release.json"
    if ! curl -fsSL -H 'Accept: application/vnd.github+json' "$api_url" -o "$json_file"; then
        err "Failed to query GitHub Releases at ${api_url}"
        return 1
    fi

    local parsed=""
    if ! parsed="$(osascript -l JavaScript - "$json_file" << 'JXA'
ObjC.import('Foundation');
function run(argv) {
  const data = $.NSData.dataWithContentsOfFile(argv[0]);
  const str = $.NSString.alloc.initWithDataEncoding(data, $.NSUTF8StringEncoding);
  const rel = JSON.parse(ObjC.unwrap(str));
  const tag = rel.tag_name || '';
  const assets = (rel.assets || []).filter(a => (a.name || '').endsWith('.zip'));
  if (!assets.length) throw 'no-zip-asset';
  const pick = assets.find(a => a.name.startsWith('AMDZen-') || a.name.startsWith('AMDZenPM-')) || assets[0];
  return [tag, pick.name, pick.browser_download_url].join('\n');
}
JXA
    )"; then
        err "No prebuilt .zip asset found in GitHub Release (${api_url})."
        return 1
    fi

    RELEASE_TAG="$(printf '%s\n' "$parsed" | sed -n '1p')"
    RELEASE_ASSET_NAME="$(printf '%s\n' "$parsed" | sed -n '2p')"
    RELEASE_ASSET_URL="$(printf '%s\n' "$parsed" | sed -n '3p')"
    ok "Release ${BOLD}${RELEASE_TAG}${RESET} (${RELEASE_ASSET_NAME})"

    local zip_path="${TMP_DIR}/${RELEASE_ASSET_NAME}"
    EXTRACTED_DIR="${TMP_DIR}/extracted"
    rm -rf "$EXTRACTED_DIR"
    mkdir -p "$EXTRACTED_DIR"

    info "Downloading ${RELEASE_ASSET_NAME}..."
    if ! curl -fL --progress-bar "$RELEASE_ASSET_URL" -o "$zip_path"; then
        err "Download failed."
        return 1
    fi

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

    local booted_dev=""
    booted_dev="$(detect_booted_efi_dev || true)"

    [[ -z "$TMP_DIR" ]] && TMP_DIR="$(mktemp -d /tmp/amdzen-install.XXXXXX)"
    local disk_plist="${TMP_DIR}/disks.plist"
    diskutil list -plist > "$disk_plist"

    local efi_list=""
    efi_list="$(osascript -l JavaScript - "$disk_plist" "$booted_dev" << 'JXA'
ObjC.import('Foundation');
function run(argv) {
  const pl = ObjC.deepUnwrap($.NSDictionary.dictionaryWithContentsOfFile(argv[0]));
  const booted = argv[1] || '';
  const rows = [];
  for (const disk of (pl.AllDisksAndPartitions || [])) {
    for (const part of (disk.Partitions || [])) {
      const ct = part.Content || '';
      if (ct === 'EFI' || ct === 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B') {
        const dev = part.DeviceIdentifier || '';
        const vol = part.VolumeName || 'EFI';
        const mb = Math.floor((part.Size || 0) / (1024 * 1024));
        const mp = part.MountPoint || '';
        const isBoot = (dev === booted) ? 1 : 0;
        rows.push({ dev, vol, mb, mp, isBoot });
      }
    }
  }
  // Put OpenCore booted EFI first
  rows.sort((a, b) => b.isBoot - a.isBoot);
  return rows.map((r, i) => `${i + 1}|${r.dev}|${r.vol}|${r.mb}MB|${r.mp}|${r.isBoot}`).join('\n');
}
JXA
)"

    printf '\n%sSelect OpenCore EFI target:%s\n' "$BOLD" "$RESET"
    local devs=() mps=()
    local i=0
    while IFS='|' read -r _idx dev vol sz mp is_boot; do
        [[ -z "$dev" ]] && continue
        i=$((i + 1))
        devs+=("$dev")
        mps+=("$mp")
        local mp_str="unmounted"
        [[ -n "$mp" ]] && mp_str="mounted at ${mp}"
        local boot_tag=""
        [[ "$is_boot" == "1" ]] && boot_tag=" ${GREEN}[OpenCore booted]${RESET}"
        printf '  %s%d)%s /dev/%s (%s, %s, %s)%s\n' "$CYAN" "$i" "$RESET" "$dev" "$vol" "$sz" "$mp_str" "$boot_tag"
    done <<< "$efi_list"
    printf '  %sc)%s Enter custom EFI/OC directory path\n' "$CYAN" "$RESET"

    local def="1"
    (( i == 0 )) && def="c"
    local choice=""
    if (( ASSUME_YES == 1 && i > 0 )); then
        choice="1"
    else
        prompt_read choice "Choose target [${def}]: " "$def"
    fi

    if [[ "$choice" == "c" || "$choice" == "C" ]]; then
        local custom=""
        prompt_read custom "Path to EFI/OC directory: " ""
        custom="${custom/#\~/$HOME}"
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
        chosen_mp="$(diskutil info "$chosen_dev" | sed -n 's/^ *Mount Point: *//p')"
    fi

    if [[ -z "$chosen_mp" || ! -f "${chosen_mp}/EFI/OC/config.plist" ]]; then
        err "OpenCore config.plist not found at ${chosen_mp}/EFI/OC/config.plist"
        return 1
    fi

    SELECTED_OC_DIR="${chosen_mp}/EFI/OC"
    ok "Using OpenCore EFI: ${SELECTED_OC_DIR}"
    return 0
}

check_opencore_vault() {
    local cfg="$1"
    local vault=""
    vault="$("$PB" -c 'Print :Misc:Security:Vault' "$cfg" 2>/dev/null || echo "Optional")"
    if [[ "$vault" != "Optional" ]]; then
        err "Misc -> Security -> Vault is '${vault}'. Editing config.plist would break boot. Set Vault to Optional first."
        return 1
    fi
    if ! plutil -lint "$cfg" >/dev/null 2>&1; then
        err "Existing config.plist is not a valid plist."
        return 1
    fi
    return 0
}

# ---- OpenCore config.plist Plan & Update Engine (JXA — zero python) ----
write_config_jxa() {
    [[ -z "$TMP_DIR" ]] && TMP_DIR="$(mktemp -d /tmp/amdzen-install.XXXXXX)"
    cat > "${TMP_DIR}/oc_config.js" << 'JXA'
ObjC.import('Foundation');

function loadPlist(p) {
  const d = $.NSData.dataWithContentsOfFile(p);
  if (!d || d.isNil()) return null;
  return $.NSPropertyListSerialization.propertyListWithDataOptionsFormatError(d, 2, null, null);
}
function ustr(o) { return (o && !o.isNil()) ? ObjC.unwrap(o) : ''; }
function ubool(o) { return (o && !o.isNil()) ? Boolean(o.boolValue) : false; }

function makeEntry(bp, exe, comment, minK) {
  const e = $.NSMutableDictionary.dictionary;
  e.setObjectForKey($('x86_64'), 'Arch');
  e.setObjectForKey($(bp), 'BundlePath');
  e.setObjectForKey($(comment), 'Comment');
  e.setObjectForKey($.NSNumber.numberWithBool(true), 'Enabled');
  e.setObjectForKey($(exe), 'ExecutablePath');
  e.setObjectForKey($(''), 'MaxKernel');
  e.setObjectForKey($(minK), 'MinKernel');
  e.setObjectForKey($('Contents/Info.plist'), 'PlistPath');
  return e;
}

const META = {
  'AMDZenPM.kext': {
    exe: 'Contents/MacOS/AMDZenPM',
    comment: 'AMD Zen CPU power management and sensors (AMDZenPM)',
    minK: '20.0.0',
  },
  'AMDZenSMC.kext': {
    exe: 'Contents/MacOS/AMDZenSMC',
    comment: 'VirtualSMC sensor plugin for AMDZenPM (AMDZenSMC)',
    minK: '20.0.0',
  },
  'AMDZenHV.kext': {
    exe: 'Contents/MacOS/AMDZenHV',
    comment: 'Native AMD-V (SVM) Hypervisor.framework backend (AMDZenHV)',
    minK: '20.0.0',
  },
};

const CONFLICTS = [
  'AMDRyzenCPUPowerManagement.kext',
  'SMCAMDProcessor.kext',
];

function run(argv) {
  // argv: [cfgPath, mode(plan|write|uninstall), disableConflicts(0|1), cleanProbe(0|1), kext1, kext2, ...]
  const cfgPath = argv[0];
  const mode = argv[1];
  const disableConflicts = argv[2] === '1';
  const cleanProbe = argv[3] === '1';
  const selected = argv.slice(4);

  const pl = loadPlist(cfgPath);
  if (!pl || pl.isNil()) throw 'cannot read ' + cfgPath;

  let kernel = pl.objectForKey('Kernel');
  if (!kernel || kernel.isNil()) { kernel = $.NSMutableDictionary.dictionary; pl.setObjectForKey(kernel, 'Kernel'); }
  let add = kernel.objectForKey('Add');
  if (!add || add.isNil()) { add = $.NSMutableArray.array; kernel.setObjectForKey(add, 'Add'); }

  const out = [];

  if (mode === 'uninstall') {
    for (let i = add.count - 1; i >= 0; i--) {
      const bp = ustr(add.objectAtIndex(i).objectForKey('BundlePath'));
      if (selected.includes(bp)) {
        add.removeObjectAtIndex(i);
        out.push('REMOVE:' + bp);
      }
    }
  } else {
    const existing = {};
    let hasLilu = false, hasVsmc = false;
    for (let i = 0; i < add.count; i++) {
      const item = add.objectAtIndex(i);
      const bp = ustr(item.objectForKey('BundlePath'));
      existing[bp] = item;
      if (bp === 'Lilu.kext' && ubool(item.objectForKey('Enabled'))) hasLilu = true;
      if (bp === 'VirtualSMC.kext' && ubool(item.objectForKey('Enabled'))) hasVsmc = true;
    }

    // Check dependencies for AMDZenSMC
    if (selected.includes('AMDZenSMC.kext')) {
      if (!hasLilu) out.push('WARN:AMDZenSMC.kext requires Lilu.kext enabled in Kernel -> Add');
      if (!hasVsmc) out.push('WARN:AMDZenSMC.kext requires VirtualSMC.kext enabled in Kernel -> Add');
    }

    // Check / disable conflicting legacy AMD power kexts
    if (selected.includes('AMDZenPM.kext') || selected.includes('AMDZenSMC.kext')) {
      for (let i = 0; i < add.count; i++) {
        const item = add.objectAtIndex(i);
        const bp = ustr(item.objectForKey('BundlePath'));
        if (CONFLICTS.includes(bp) && ubool(item.objectForKey('Enabled'))) {
          out.push('CONFLICT:' + bp);
          if (disableConflicts) {
            item.setObjectForKey($.NSNumber.numberWithBool(false), 'Enabled');
            out.push('DISABLE:' + bp);
          }
        }
      }
    }

    // Remove selected kexts before re-inserting in deterministic load order
    for (let i = add.count - 1; i >= 0; i--) {
      const bp = ustr(add.objectAtIndex(i).objectForKey('BundlePath'));
      if (selected.includes(bp)) add.removeObjectAtIndex(i);
    }

    // Find safe insertion index right after Lilu / VirtualSMC / existing AMDZenPM
    let insertIdx = add.count;
    let anchor = -1;
    for (let i = 0; i < add.count; i++) {
      const bp = ustr(add.objectAtIndex(i).objectForKey('BundlePath'));
      if (bp === 'Lilu.kext' || bp === 'VirtualSMC.kext' || bp === 'AMDZenPM.kext') {
        anchor = i;
      }
    }
    if (anchor >= 0) insertIdx = anchor + 1;

    const order = ['AMDZenPM.kext', 'AMDZenSMC.kext', 'AMDZenHV.kext'];
    const ordered = order.filter(k => selected.includes(k)).concat(selected.filter(k => !order.includes(k)));

    for (const bp of ordered) {
      const m = META[bp] || { exe: 'Contents/MacOS/' + bp.replace(/\.kext$/, ''), comment: bp, minK: '20.0.0' };
      const old = existing[bp];
      const comment = (old && ustr(old.objectForKey('Comment'))) ? ustr(old.objectForKey('Comment')) : m.comment;
      const entry = makeEntry(bp, m.exe, comment, m.minK);
      add.insertObjectAtIndex(entry, insertIdx);
      insertIdx++;
      out.push((old ? 'UPDATE:' : 'ADD:') + bp);
    }

    // Check obsolete -amdzenhvprobe boot-arg (no boot-arg is needed for AMDZenHV!)
    const nv = pl.objectForKey('NVRAM');
    const guid = '7C436110-AB2A-4BBB-A880-FE41995C9F82';
    if (nv && !nv.isNil()) {
      const nvAdd = nv.objectForKey('Add');
      if (nvAdd && !nvAdd.isNil()) {
        const apple = nvAdd.objectForKey(guid);
        if (apple && !apple.isNil()) {
          const ba = ustr(apple.objectForKey('boot-args'));
          const tokens = ba.split(/\s+/).filter(Boolean);
          if (tokens.includes('-amdzenhvprobe')) {
            out.push('LEGACY_PROBE_ARG');
            if (cleanProbe) {
              const cleaned = tokens.filter(t => t !== '-amdzenhvprobe').join(' ');
              apple.setObjectForKey($(cleaned), 'boot-args');
              out.push('CLEAN_BOOTARG:-amdzenhvprobe');
            }
          }
        }
      }
    }
  }

  if (mode === 'write' || mode === 'uninstall') {
    const outData = $.NSPropertyListSerialization.dataWithPropertyListFormatOptionsError(pl, 100, 0, null);
    if (!outData || outData.isNil() || !outData.writeToFileAtomically(cfgPath, true)) {
      throw 'failed to write ' + cfgPath;
    }
  }
  return out.join('\n');
}
JXA
}

make_backup_dir() {
    local real_home="$HOME"
    if [[ -n "${SUDO_USER:-}" ]]; then
        real_home="$(eval echo "~${SUDO_USER}")"
    fi
    local bdir="${real_home}/Desktop/AMDZen-backup-$(date +%Y%m%d-%H%M%S)"
    mkdir -p "${bdir}/Kexts"
    echo "$bdir"
}

# ---- Install / Update Flow (with Plan Preview + Desktop Backup) ----
do_install_update() {
    fetch_release_zip || return 1

    local avail_paths=() avail_names=() avail_vers=()
    while IFS= read -r kpath; do
        [[ -z "$kpath" ]] && continue
        avail_paths+=("$kpath")
        avail_names+=("$(basename "$kpath")")
        avail_vers+=("$(bundle_version "$kpath")")
    done < <(find "$EXTRACTED_DIR" -maxdepth 3 -name '*.kext' -type d | sort)

    if (( ${#avail_names[@]} == 0 )); then
        err "No .kext bundles found inside ${RELEASE_ASSET_NAME}."
        return 1
    fi

    select_opencore_dir || return 1
    local cfg="${SELECTED_OC_DIR}/config.plist"
    local kexts_dir="${SELECTED_OC_DIR}/Kexts"
    check_opencore_vault "$cfg" || return 1

    # Interactive multi-select (default: all selected)
    local sel=()
    for (( idx=0; idx<${#avail_names[@]}; idx++ )); do
        sel+=(1)
    done

    if (( ASSUME_YES == 0 )); then
        while true; do
            printf '\n%sKexts available in release %s:%s\n' "$BOLD" "$RELEASE_TAG" "$RESET"
            for (( idx=0; idx<${#avail_names[@]}; idx++ )); do
                local mark="[ ]"
                (( sel[idx] == 1 )) && mark="${GREEN}[x]${RESET}"
                local kname="${avail_names[$idx]}"
                local kver="${avail_vers[$idx]}"
                local efi_ver
                efi_ver="$(bundle_version "${kexts_dir}/${kname}")"
                local status_txt="new"
                if [[ -n "$efi_ver" ]]; then
                    if ver_lt "$efi_ver" "$kver"; then
                        status_txt="EFI: v${efi_ver} -> v${kver}"
                    else
                        status_txt="EFI: v${efi_ver} (up to date)"
                    fi
                fi
                printf '  %s%d)%s %s %-16s v%-7s (%s)\n' "$CYAN" "$((idx+1))" "$RESET" "$mark" "$kname" "$kver" "$status_txt"
            done
            printf '  %sToggle (1-%d), "a" all, or press Enter to preview plan:%s ' "$DIM" "${#avail_names[@]}" "$RESET"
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
    fi

    local chosen_paths=() chosen_names=() chosen_vers=()
    for (( idx=0; idx<${#avail_names[@]}; idx++ )); do
        if (( sel[idx] == 1 )); then
            chosen_paths+=("${avail_paths[$idx]}")
            chosen_names+=("${avail_names[$idx]}")
            chosen_vers+=("${avail_vers[$idx]}")
        fi
    done

    if (( ${#chosen_names[@]} == 0 )); then
        warn "No kexts selected."
        return 0
    fi

    write_config_jxa
    local plan=""
    plan="$(osascript -l JavaScript "${TMP_DIR}/oc_config.js" "$cfg" plan 0 0 "${chosen_names[@]}" 2>&1)" || {
        err "Failed to analyze config.plist: ${plan}"
        return 1
    }

    local has_conflict=0 has_probe=0
    grep -q '^CONFLICT:' <<< "$plan" && has_conflict=1
    grep -q '^LEGACY_PROBE_ARG$' <<< "$plan" && has_probe=1

    # Print clear Plan preview BEFORE changing anything
    printf '\n'
    info "Install plan (${SELECTED_OC_DIR})"
    for (( idx=0; idx<${#chosen_names[@]}; idx++ )); do
        local name="${chosen_names[$idx]}"
        local ver="${chosen_vers[$idx]}"
        local old_ver
        old_ver="$(bundle_version "${kexts_dir}/${name}")"
        if [[ -z "$old_ver" ]]; then
            ok "install ${name} v${ver}"
        elif ver_lt "$old_ver" "$ver" || (( FORCE == 1 )); then
            ok "update  ${name} v${old_ver} -> v${ver}"
        else
            ok "keep    ${name} v${old_ver} (re-sync config.plist; use --force to overwrite)"
        fi
    done
    while IFS= read -r line; do
        case "$line" in
            ADD:*)              ok "config.plist: add ${line#ADD:} to Kernel -> Add (no boot-args required)" ;;
            UPDATE:*)           ok "config.plist: keep/order ${line#UPDATE:} in Kernel -> Add" ;;
            CONFLICT:*)         warn "conflicting kext enabled in config.plist: ${line#CONFLICT:}" ;;
            LEGACY_PROBE_ARG)   warn "obsolete '-amdzenhvprobe' found in boot-args (AMDZenHV needs no boot-arg)" ;;
            WARN:*)             warn "${line#WARN:}" ;;
        esac
    done <<< "$plan"

    if (( DRY_RUN == 1 )); then
        info "Dry run: nothing changed."
        return 0
    fi

    local disable_conflicts=0 clean_probe=0
    if (( has_conflict == 1 )); then
        if prompt_yn "Disable conflicting legacy AMD kext(s) in config.plist?" "y"; then
            disable_conflicts=1
        fi
    fi
    if (( has_probe == 1 )); then
        if prompt_yn "Remove obsolete '-amdzenhvprobe' from boot-args?" "y"; then
            clean_probe=1
        fi
    fi

    if ! prompt_yn "Apply these changes to ${SELECTED_OC_DIR}?" "y"; then
        warn "Cancelled. Nothing changed."
        return 0
    fi

    # Backup config.plist & replaced kexts to ~/Desktop/AMDZen-backup-<date>
    local backup_dir=""
    backup_dir="$(make_backup_dir)"
    cp "$cfg" "${backup_dir}/config.plist"
    ok "Backup saved to ${backup_dir}"

    mkdir -p "$kexts_dir"
    for (( idx=0; idx<${#chosen_names[@]}; idx++ )); do
        local src="${chosen_paths[$idx]}"
        local name="${chosen_names[$idx]}"
        local ver="${chosen_vers[$idx]}"
        local dst="${kexts_dir}/${name}"
        local old_ver
        old_ver="$(bundle_version "$dst")"
        if [[ -z "$old_ver" ]] || ver_lt "$old_ver" "$ver" || (( FORCE == 1 )); then
            if [[ -d "$dst" ]]; then
                mv "$dst" "${backup_dir}/Kexts/${name}"
            fi
            cp -R "$src" "$dst"
            ok "Installed ${name} v${ver}"
        fi
    done

    local write_out=""
    if ! write_out="$(osascript -l JavaScript "${TMP_DIR}/oc_config.js" "$cfg" write "$disable_conflicts" "$clean_probe" "${chosen_names[@]}" 2>&1)"; then
        cp "${backup_dir}/config.plist" "$cfg"
        err "config.plist update failed (restored from backup): ${write_out}"
        return 1
    fi
    if ! plutil -lint "$cfg" >/dev/null 2>&1; then
        cp "${backup_dir}/config.plist" "$cfg"
        err "config.plist failed validation after edit (restored from backup)."
        return 1
    fi
    ok "Updated ${cfg}"

    printf '\n%s%sDone! Reboot macOS to load the updated kext(s).%s\n' "$BOLD" "$GREEN" "$RESET"
    printf '  After reboot: %ssysctl kern.hv_support kern.amdzenhv kern.amdzen.governor%s\n' "$DIM" "$RESET"
}

# ---- Uninstall Flow ----
do_uninstall() {
    select_opencore_dir || return 1
    local cfg="${SELECTED_OC_DIR}/config.plist"
    local kexts_dir="${SELECTED_OC_DIR}/Kexts"
    check_opencore_vault "$cfg" || return 1

    local installed=()
    for k in AMDZenPM.kext AMDZenSMC.kext AMDZenHV.kext; do
        [[ -d "${kexts_dir}/${k}" ]] && installed+=("$k")
    done

    if (( ${#installed[@]} == 0 )); then
        warn "No AMDZen*.kext bundles found in ${kexts_dir}."
        return 0
    fi

    printf '\n%sInstalled AMDZen kexts in %s:%s\n' "$BOLD" "$kexts_dir" "$RESET"
    local idx=0
    for k in "${installed[@]}"; do
        idx=$((idx + 1))
        printf '  %s%d)%s %s (v%s)\n' "$CYAN" "$idx" "$RESET" "$k" "$(bundle_version "${kexts_dir}/${k}")"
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

    if (( DRY_RUN == 1 )); then
        info "Dry run: would remove ${to_remove[*]} from ${SELECTED_OC_DIR}."
        return 0
    fi

    if ! prompt_yn "Remove ${to_remove[*]} from ${SELECTED_OC_DIR}?" "n"; then
        warn "Cancelled."
        return 0
    fi

    local backup_dir=""
    backup_dir="$(make_backup_dir)"
    cp "$cfg" "${backup_dir}/config.plist"
    ok "Backup saved to ${backup_dir}"

    for k in "${to_remove[@]}"; do
        mv "${kexts_dir}/${k}" "${backup_dir}/Kexts/${k}"
        ok "Removed ${k} (moved to backup)"
    done

    write_config_jxa
    osascript -l JavaScript "${TMP_DIR}/oc_config.js" "$cfg" uninstall 0 0 "${to_remove[@]}" >/dev/null
    if ! plutil -lint "$cfg" >/dev/null 2>&1; then
        cp "${backup_dir}/config.plist" "$cfg"
        err "config.plist invalid after uninstall (restored from backup)."
        return 1
    fi
    ok "Updated ${cfg}. Reboot macOS to finish."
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
  --efi <dir>       EFI root directory containing EFI/OC (e.g. /Volumes/EFI)
  --oc-dir <path>   OpenCore directory directly (e.g. /Volumes/EFI/EFI/OC)
  --dry-run         Show what would change without modifying EFI or config.plist
  --force           Reinstall even if EFI already has the same version
  --yes, -y         Apply changes without asking for confirmation
  --status          Show live AMDZenPM / AMDZenSMC / AMDZenHV status
  -h, --help        Show this help message
EOF
}

while (( $# > 0 )); do
    case "$1" in
        --version)  REQUESTED_VERSION="${2:?}"; shift 2 ;;
        --efi)      PRESET_OC_DIR="${2:?}/EFI/OC"; shift 2 ;;
        --oc-dir)   PRESET_OC_DIR="${2:?}"; shift 2 ;;
        --dry-run)  DRY_RUN=1; shift ;;
        --force)    FORCE=1; shift ;;
        --yes|-y)   ASSUME_YES=1; shift ;;
        --status)   ACTION="status"; shift ;;
        -h|--help)  usage; exit 0 ;;
        *)          err "Unknown option: $1"; usage; exit 1 ;;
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
