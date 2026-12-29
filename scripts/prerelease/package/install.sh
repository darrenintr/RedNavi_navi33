#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# RedNavi macOS Tahoe (26.x / Darwin 25) RX 7600 (Navi 33, 1002:7480)
# Install with local AMFIAnchor signing. Ad-hoc signing is available for staged tests.

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
LIB_PREFIX="/Library"
STAGE_ROOT=""
EFI_PATH=""
CA_DIR=""
RCODESIGN_BIN=""
SIGN_MODE="auto"
SKIP_KEXTS=0
SKIP_METAL=0
SKIP_GPU_CHECK=0
ALLOW_OTHER_MACOS=0
SKIP_KMUTIL=0
DRY_RUN=0
NO_PROMPT=0
FORCE=0
FORCE_KMUTIL=0

REQUIRED_BOOT_ARGS="agdpmod=pikera rednavi_navi33_unsafe_p4=1 rednavi_navi33_vram_owner_probe=1 rednavi_navi33_irq=1 rednavi_navi33_gfx_queue=1 rednavi_navi33_vm=1 rednavi_navi33_live_scanout=1 rednavi_navi33_fb=1 rednavi_accel2=3 rednavi_mtl_gate=2 rednavi_vram_zero=1 rednavi_navi33_modeset=1 rednavi_dcn_vbl_irq=1"

say()  { printf '%s\n' "$*"; }
info() { printf '[INFO] %s\n' "$*"; }
ok()   { printf '[OK]   %s\n' "$*"; }
warn() { printf '[WARN] %s\n' "$*" >&2; }
err()  { printf '[ERROR] %s\n' "$*" >&2; }
die()  { err "$*"; exit 1; }

usage() {
  cat <<'EOF'
用法：sudo bash ./install.sh [選項]

用途：
  在 macOS Tahoe (26.x / Darwin 25, x86_64) 上安裝 RedNavi RX 7600 (Navi 33, 1002:7480)
  預編譯驅動（RedNaviNavi33P4.kext、RedNaviFB.kext、RedNaviAccel2.kext、RedNaviMTLDriver.bundle）。

選項：
  --efi <路徑>           自動備份並更新指定的 OpenCore EFI（例如 /Volumes/EFI 或 /Volumes/EFI/EFI）
                         複製 RedNaviNavi33P4.kext、更新 Kernel -> Add 與必要 boot-args
  --sign-mode <模式>     Metal 外掛簽署模式：auto（預設，使用 AMFIAnchor）| anchor | adhoc（限暫存測試）
  --ca-dir <目錄>        指定本機 AMFIAnchor CA 目錄（預設會檢查 ~/.rednavi-anchor-ca）
  --rcodesign <路徑>     指定 rcodesign 0.29.0 執行檔路徑
  --skip-kexts           只安裝 RedNaviMTLDriver.bundle，略過 /Library/Extensions kext
  --skip-metal           只安裝 kext，略過 RedNaviMTLDriver.bundle
  --skip-gpu-check       略過 RX 7600 (1002:7480) PCI 偵測檢查
  --allow-other-macos    允許在非 macOS Tahoe (Darwin 25) 上執行（風險自負）
  --force                略過部分環境警告強制繼續
  --force-kmutil         即使 kext 相同也強制重建 Auxiliary Kernel Collection
  --dry-run              只執行檢查並顯示計畫動作，不修改系統或 EFI
  --no-prompt            不進行互動詢問（適合自動化腳本）
  --stage-root <目錄>    測試用途：將 /Library 安裝目標改導至指定暫存目錄（需搭配 --skip-kmutil）
  --skip-kmutil          測試用途：略過執行 kmutil install --update-all
  -h, --help             顯示此說明

安全提醒：
  * 測試前請務必準備可開機的救援 EFI USB，並建議開啟 SSH 或準備備用顯示輸出。
  * 安裝完成後請「重新開機」，切勿執行 killall WindowServer。
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --efi)              [ $# -ge 2 ] || die "--efi 需要路徑參數"; EFI_PATH="$2"; shift 2 ;;
    --sign-mode)        [ $# -ge 2 ] || die "--sign-mode 需要模式參數"; SIGN_MODE="$2"; shift 2 ;;
    --ca-dir)           [ $# -ge 2 ] || die "--ca-dir 需要目錄參數"; CA_DIR="$2"; shift 2 ;;
    --rcodesign)        [ $# -ge 2 ] || die "--rcodesign 需要執行檔路徑"; RCODESIGN_BIN="$2"; shift 2 ;;
    --skip-kexts)       SKIP_KEXTS=1; shift ;;
    --skip-metal)       SKIP_METAL=1; shift ;;
    --skip-gpu-check)   SKIP_GPU_CHECK=1; shift ;;
    --allow-other-macos) ALLOW_OTHER_MACOS=1; shift ;;
    --force)            FORCE=1; shift ;;
    --force-kmutil)     FORCE_KMUTIL=1; shift ;;
    --dry-run)          DRY_RUN=1; shift ;;
    --no-prompt)        NO_PROMPT=1; shift ;;
    --stage-root)       [ $# -ge 2 ] || die "--stage-root 需要目錄參數"; STAGE_ROOT="$2"; shift 2 ;;
    --skip-kmutil)      SKIP_KMUTIL=1; shift ;;
    -h|--help)          usage; exit 0 ;;
    *)                  die "未知參數：$1（使用 --help 查看說明）" ;;
  esac
done

case "$SIGN_MODE" in
  auto|adhoc|anchor) ;;
  *) die "無效的 --sign-mode：${SIGN_MODE}（可選：auto | adhoc | anchor）" ;;
esac

if [ -n "$STAGE_ROOT" ]; then
  if [ "$SKIP_KMUTIL" -ne 1 ] && [ "$DRY_RUN" -ne 1 ]; then
    die "--stage-root 必須搭配 --skip-kmutil 或 --dry-run 使用"
  fi
  STAGE_ROOT=$(cd "$STAGE_ROOT" && pwd -P) || die "--stage-root 必須是現有目錄"
  [ "$STAGE_ROOT" != "/" ] || die "--stage-root 必須是專用暫存目錄"
  LIB_PREFIX="$STAGE_ROOT/Library"
  if [[ "$LIB_PREFIX" -ef /Library || "$STAGE_ROOT" -ef /System/Volumes/Data ]]; then
    die "暫存目錄不可指向目前系統的 Library。"
  fi
  for path in "$LIB_PREFIX" "$LIB_PREFIX/Extensions" "$LIB_PREFIX/GPUBundles" \
              "$LIB_PREFIX/RedNavi" "$LIB_PREFIX/RedNavi/Backups"; do
    [ ! -L "$path" ] || die "暫存目標不可為符號連結：$path"
  done
  if [ -n "$EFI_PATH" ] && [ "$DRY_RUN" -eq 0 ]; then
    EFI_PATH=$(cd "$EFI_PATH" && pwd -P) || die "找不到 --efi 目錄"
    case "$EFI_PATH/" in
      "$STAGE_ROOT/"*) ;;
      *) die "--stage-root 搭配 --efi 時，EFI 必須是暫存目錄下的測試副本" ;;
    esac
  fi
fi

# Determine invoking user's home (so sudo finds ~/.rednavi-anchor-ca and ~/.cargo/bin/rcodesign).
REAL_HOME="$HOME"
if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != "root" ]; then
  if command -v dscl >/dev/null 2>&1; then
    FOUND_HOME=$(dscl . -read "/Users/$SUDO_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}' || true)
    [ -n "$FOUND_HOME" ] && REAL_HOME="$FOUND_HOME"
  fi
fi

# 1. Check OS, arch, root.
[ "$(uname -s)" = "Darwin" ] || die "此安裝腳本僅支援 macOS。"
[ "$(uname -m)" = "x86_64" ] || die "目前僅支援 x86_64 架構（偵測到 $(uname -m)）。"

OS_VER=$(sw_vers -productVersion 2>/dev/null || echo "unknown")
OS_BUILD=$(sw_vers -buildVersion 2>/dev/null || echo "unknown")
DARWIN_MAJOR=$(uname -r | cut -d. -f1)
info "偵測系統：macOS $OS_VER ($OS_BUILD), Darwin $(uname -r), x86_64"

if [ "$DARWIN_MAJOR" != "25" ] && [ "$ALLOW_OTHER_MACOS" -ne 1 ]; then
  die "此預編譯驅動目前僅針對 macOS Tahoe (26.x / Darwin 25) 驗證。若確定要在 Darwin $DARWIN_MAJOR 測試，請加上 --allow-other-macos。"
fi

if [ "$DRY_RUN" -eq 0 ] && [ -z "$STAGE_ROOT" ] && [ "$(id -u)" -ne 0 ]; then
  die "請使用 sudo 執行：sudo bash \"$0\" $*"
fi
if [ "$DRY_RUN" -eq 0 ] && [ -z "$STAGE_ROOT" ] && [ "$SKIP_KEXTS" -eq 0 ]; then
  [ "$SKIP_KMUTIL" -eq 0 ] || die "正式安裝 kext 不可略過 AuxKC 更新。"
  [ -f "$SCRIPT_DIR/check-auxkc.py" ] || die "缺少 check-auxkc.py，請確認解壓縮是否完整。"
fi

# 2. Verify package files and SHA-256 integrity.
[ -f "$SCRIPT_DIR/SHA256SUMS" ] || die "找不到 SHA256SUMS，請確認解壓縮是否完整。"
if [ "$SKIP_KEXTS" -eq 0 ]; then
  [ -d "$SCRIPT_DIR/kexts/RedNaviNavi33P4.kext" ] || die "缺少 kexts/RedNaviNavi33P4.kext"
  [ -d "$SCRIPT_DIR/kexts/RedNaviFB.kext" ] || die "缺少 kexts/RedNaviFB.kext"
  [ -d "$SCRIPT_DIR/kexts/RedNaviAccel2.kext" ] || die "缺少 kexts/RedNaviAccel2.kext"
fi
if [ "$SKIP_METAL" -eq 0 ]; then
  [ -d "$SCRIPT_DIR/bundles/RedNaviMTLDriver.bundle" ] || die "缺少 bundles/RedNaviMTLDriver.bundle"
fi

info "正在驗證預編譯檔案完整性 (SHA256SUMS)..."
(cd "$SCRIPT_DIR" && /usr/bin/shasum -a 256 -c SHA256SUMS >/dev/null) || die "SHA256SUMS 驗證失敗！檔案可能已損毀或被竄改。"
ok "所有驅動檔案 SHA-256 驗證通過。"

# 3. Check GPU PCI ID (1002:7480 RX 7600 / Navi 33).
if [ "$SKIP_GPU_CHECK" -eq 0 ]; then
  GPU_CHECK=$(python3 -I - <<'PY'
import plistlib, subprocess, sys
try:
    raw = subprocess.check_output(["ioreg", "-a", "-r", "-c", "IOPCIDevice"], stderr=subprocess.DEVNULL)
    items = plistlib.loads(raw)
except Exception as e:
    print(f"ERR:{e}")
    sys.exit(0)
found_7480 = False
amd = []
def walk(nodes):
    global found_7480
    for it in nodes:
        if not isinstance(it, dict):
            continue
        vid = it.get("vendor-id")
        did = it.get("device-id")
        if isinstance(vid, (bytes, bytearray)) and len(vid) >= 2 and isinstance(did, (bytes, bytearray)) and len(did) >= 2:
            v = int.from_bytes(vid[:2], "little")
            d = int.from_bytes(did[:2], "little")
            if v == 0x1002:
                if d == 0x7480:
                    found_7480 = True
                cc = it.get("class-code")
                if isinstance(cc, (bytes, bytearray)) and len(cc) >= 3 and cc[2] == 0x03:
                    amd.append(f"{v:04x}:{d:04x}")
                elif not isinstance(cc, (bytes, bytearray)):
                    amd.append(f"{v:04x}:{d:04x}")
        children = it.get("IORegistryEntryChildren")
        if isinstance(children, list):
            walk(children)
walk(items)
print(("OK:" if found_7480 else "MISS:") + ",".join(sorted(set(amd))))
PY
)
  case "$GPU_CHECK" in
    OK:*) ok "偵測到 RX 7600 / Navi 33 (1002:7480)。" ;;
    MISS:*)
      FOUND_AMD="${GPU_CHECK#MISS:}"
      warn "未偵測到 AMD RX 7600 (1002:7480)。偵測到的 AMD PCI 裝置：${FOUND_AMD:-無}"
      if [ "$FORCE" -ne 1 ] && [ "$DRY_RUN" -eq 0 ]; then
        die "此 Tahoe 預編譯包主要支援 RX 7600 (Navi 33, 1002:7480)。若要預先安裝請加上 --skip-gpu-check。"
      fi
      ;;
    *)
      warn "無法讀取 PCI 裝置清單（${GPU_CHECK}）。"
      if [ "$FORCE" -ne 1 ] && [ "$DRY_RUN" -eq 0 ] && [ -z "$STAGE_ROOT" ]; then
        die "請確認顯示卡，或使用 --skip-gpu-check 預先安裝。"
      fi
      ;;
  esac
fi

# 4. Check SIP status.
SIP_OUT=$(csrutil status 2>/dev/null || true)
SIP_KEXT_OK=0
SIP_FS_OK=0
if [[ "$SIP_OUT" == *"System Integrity Protection status: disabled."* ]]; then
  SIP_KEXT_OK=1
  SIP_FS_OK=1
else
  [[ "$SIP_OUT" == *"Kext Signing: disabled"* ]] && SIP_KEXT_OK=1
  [[ "$SIP_OUT" == *"Filesystem Protections: disabled"* ]] && SIP_FS_OK=1
fi

if [ "$SIP_KEXT_OK" -eq 1 ] && [ "$SIP_FS_OK" -eq 1 ]; then
  ok "SIP 設定符合需求（Kext Signing 與 Filesystem Protections 皆已停用）。"
else
  warn "SIP 尚未放寬到允許載入第三方 AuxKC kext。"
  if [ "$SKIP_KEXTS" -eq 0 ] && [ "$DRY_RUN" -eq 0 ] && [ "$FORCE" -ne 1 ] && [ -z "$STAGE_ROOT" ]; then
    die "目前環境不符合 kext 安裝條件。請先確認實驗機的 OpenCore 與復原設定。"
  fi
fi

# 5. Detect AMFI mode (amfi=0x80 vs AMFIAnchor).
BOOTARGS=$(sysctl -n kern.bootargs 2>/dev/null || true)
HAS_AMFI_FLAG=$(python3 -I - "$BOOTARGS" <<'PY'
import re, sys
args = sys.argv[1].split()
ok = False
for tok in args:
    if tok == "amfi_get_out_of_my_way=1":
        ok = True
    elif tok.startswith("amfi="):
        val = tok.split("=", 1)[1]
        try:
            num = int(val, 0)
            if (num & 0x80) != 0:
                ok = True
        except ValueError:
            pass
print("1" if ok else "0")
PY
)
HAS_AMFI_ANCHOR=0
LOADED_KEXTS=$(kmutil showloaded --list-only 2>/dev/null || true)
if [[ "$LOADED_KEXTS" == *"org.b00t0x.AMFIAnchor"* ]]; then
  HAS_AMFI_ANCHOR=1
fi

info "AMFI 狀態：amfi=0x80=${HAS_AMFI_FLAG}, AMFIAnchor已載入=${HAS_AMFI_ANCHOR}"

EFFECTIVE_SIGN_MODE="$SIGN_MODE"
[ "$EFFECTIVE_SIGN_MODE" != "auto" ] || EFFECTIVE_SIGN_MODE="anchor"

find_ca_dir() {
  local cand
  for cand in \
    "$CA_DIR" \
    "${REDNAVI_CA_DIR:-}" \
    "$REAL_HOME/.rednavi-anchor-ca" \
    "$HOME/.rednavi-anchor-ca"; do
    [ -n "$cand" ] || continue
    if [ -f "$cand/leaf.key.pem" ] && [ -f "$cand/leaf.cert.pem" ] && \
       [ -f "$cand/intermediate.cert.pem" ] && [ -f "$cand/root.cert.pem" ]; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  return 1
}

find_rcodesign() {
  local cand
  if [ -n "$RCODESIGN_BIN" ]; then
    [ -x "$RCODESIGN_BIN" ] || die "指定的 --rcodesign 不可執行：$RCODESIGN_BIN"
    printf '%s\n' "$RCODESIGN_BIN"
    return 0
  fi
  for cand in \
    "${REDNAVI_RCODESIGN:-}" \
    "$(command -v rcodesign 2>/dev/null || true)" \
    "/usr/local/bin/rcodesign" \
    "/opt/homebrew/bin/rcodesign" \
    "/opt/local/bin/rcodesign" \
    "$REAL_HOME/.cargo/bin/rcodesign" \
    "$REAL_HOME/rednavi/toolchain/rcodesign-0.29.0/apple-codesign-0.29.0-x86_64-apple-darwin/rcodesign"; do
    [ -n "$cand" ] || continue
    if [ -x "$cand" ]; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  return 1
}

RESOLVED_CA=""
RESOLVED_RCODESIGN=""
if [ "$SKIP_METAL" -eq 0 ]; then
  metal_preflight_blocked=0
  if [ "$EFFECTIVE_SIGN_MODE" = "anchor" ]; then
    if [ -z "$STAGE_ROOT" ] && [ "$HAS_AMFI_ANCHOR" -ne 1 ]; then
      err "安裝 Metal 需要已載入的 AMFIAnchor.kext 與對應本機憑證。"
      metal_preflight_blocked=1
    fi
    if ! RESOLVED_CA=$(find_ca_dir); then
      err "找不到本機 3 層簽署憑證。請用 --ca-dir 指定憑證目錄。"
      metal_preflight_blocked=1
    fi
    if ! RESOLVED_RCODESIGN=$(find_rcodesign) || \
       [ "$("$RESOLVED_RCODESIGN" --version)" != "apple-codesign 0.29.0" ]; then
      err "請用 --rcodesign 指定 rcodesign 0.29.0。"
      metal_preflight_blocked=1
    fi
  elif [ -z "$STAGE_ROOT" ]; then
    err "ad-hoc Metal 僅供 --stage-root 暫存測試；正式安裝請使用本機 AMFIAnchor 簽署。"
    metal_preflight_blocked=1
  fi
  if [ "$metal_preflight_blocked" -eq 1 ] && [ "$DRY_RUN" -eq 0 ]; then
    exit 1
  fi
fi

# Interactive hint for OpenCore EFI when running in a terminal without --efi.
if [ -z "$EFI_PATH" ] && [ "$SKIP_KEXTS" -eq 0 ] && [ "$NO_PROMPT" -eq 0 ] && [ "$DRY_RUN" -eq 0 ] && [ -t 0 ] && [ -z "$STAGE_ROOT" ]; then
  if [ -d "/Volumes/EFI/OC" ] || [ -d "/Volumes/EFI/EFI/OC" ]; then
    say ""
    info "偵測到已掛載的 /Volumes/EFI。"
    printf '是否要自動備份並更新 /Volumes/EFI 中的 OpenCore（寫入 RedNaviNavi33P4.kext 與必要 boot-args）？ [y/N]: '
    read -r ans
    case "$ans" in
      y|Y|yes|YES) EFI_PATH="/Volumes/EFI" ;;
      *) info "已略過自動更新 EFI；稍後將顯示手動設定說明。" ;;
    esac
  fi
fi

# Helper: patch OpenCore EFI config.plist and install RedNaviNavi33P4.kext.
resolve_efi_oc_dir() {
  local p="$1"
  if [ -f "$p/OC/config.plist" ]; then
    printf '%s\n' "$p/OC"
  elif [ -f "$p/EFI/OC/config.plist" ]; then
    printf '%s\n' "$p/EFI/OC"
  else
    return 1
  fi
}

install_efi() {
  local efi_input="$1"
  local py_mode="$2"
  local oc_dir path
  oc_dir=$(resolve_efi_oc_dir "$efi_input") || die "在 $efi_input 找不到 OC/config.plist 或 EFI/OC/config.plist"
  oc_dir=$(cd "$oc_dir" && pwd -P)
  if [ -n "$STAGE_ROOT" ] && [ "$py_mode" != "dry-run" ]; then
    case "$oc_dir/" in
      "$STAGE_ROOT/"*) ;;
      *) die "OpenCore 目錄位於暫存目錄之外：$oc_dir" ;;
    esac
    for path in "$oc_dir/config.plist" "$oc_dir/Kexts" "$oc_dir/RedNavi-Backups"; do
      [ ! -L "$path" ] || die "暫存 EFI 目標不可為符號連結：$path"
    done
  fi
  local cfg="$oc_dir/config.plist"
  local kexts_dir="$oc_dir/Kexts"
  local backup_dir="$oc_dir/RedNavi-Backups"
  local stamp
  stamp=$(python3 -I -c 'import time; print(time.strftime("%Y%m%d-%H%M%S-") + str(time.time_ns()))')

  info "目標 OpenCore：$oc_dir"
  local staged_efi="" old_efi="" check_anchor=1 efi_kext="$kexts_dir/RedNaviNavi33P4.kext"
  if [ "$py_mode" = "apply" ]; then
    mkdir -p "$kexts_dir"
    staged_efi=$(mktemp -d "$kexts_dir/.rednavi-stage.XXXXXXXX")
    if ! ditto --norsrc --noextattr --noqtn "$SCRIPT_DIR/kexts/RedNaviNavi33P4.kext" \
        "$staged_efi/RedNaviNavi33P4.kext"; then
      rm -rf "$staged_efi"
      die "無法暫存 EFI kext"
    fi
    if [ -e "$efi_kext" ] || [ -L "$efi_kext" ]; then
      old_efi="$backup_dir/RedNaviNavi33P4-$stamp.kext"
      mkdir -p "$backup_dir"
      [ ! -e "$old_efi" ] && [ ! -L "$old_efi" ] || die "備份名稱已存在：$old_efi"
    fi
  fi

  if [ "$SKIP_METAL" -eq 1 ] || [ -n "$STAGE_ROOT" ]; then
    check_anchor=0
  fi
  if ! python3 -I - "$cfg" "$REQUIRED_BOOT_ARGS" "$check_anchor" "$py_mode" "$backup_dir/config.plist.$stamp" <<'PY'
import os, plistlib, shutil, subprocess, sys, tempfile

cfg_path, req_str, check_anchor, mode, backup_path = sys.argv[1:6]
req_args = req_str.split()

with open(cfg_path, "rb") as fp:
    data = plistlib.load(fp)

if not isinstance(data, dict):
    sys.exit("[ERROR] config.plist 根節點不是字典")

kernel = data.setdefault("Kernel", {})
add_list = kernel.setdefault("Add", [])
if not isinstance(add_list, list):
    sys.exit("[ERROR] Kernel -> Add 不是陣列")

anchor_enabled = any(
    isinstance(e, dict) and e.get("Enabled") and os.path.basename(str(e.get("BundlePath", ""))) == "AMFIAnchor.kext"
    for e in add_list
)

if any(isinstance(e, dict) and e.get("Enabled") is True
       and os.path.basename(str(e.get("BundlePath", ""))) == "RedNavi.kext" for e in add_list):
    sys.exit("[ERROR] RedNavi.kext 已啟用。請先停用舊版 kext，再安裝 Navi33P4。")

entry = {
    "Arch": "x86_64",
    "BundlePath": "RedNaviNavi33P4.kext",
    "Comment": "RedNavi Navi 33 (RX 7600) kernel driver (Tahoe)",
    "Enabled": True,
    "ExecutablePath": "Contents/MacOS/RedNaviNavi33P4",
    "MaxKernel": "",
    "MinKernel": "25.0.0",
    "PlistPath": "Contents/Info.plist",
}

found_idx = None
for i, item in enumerate(add_list):
    if isinstance(item, dict) and item.get("BundlePath") == "RedNaviNavi33P4.kext":
        found_idx = i
        break

kext_action = ""
if found_idx is None:
    add_list.append(entry)
    kext_action = "新增 Kernel -> Add: RedNaviNavi33P4.kext (MinKernel=25.0.0, Enabled=true)"
else:
    cur = dict(add_list[found_idx])
    cur["Arch"] = "x86_64"
    cur["Enabled"] = True
    cur["ExecutablePath"] = "Contents/MacOS/RedNaviNavi33P4"
    cur["PlistPath"] = "Contents/Info.plist"
    if not cur.get("MinKernel"):
        cur["MinKernel"] = "25.0.0"
    add_list[found_idx] = cur
    kext_action = "更新現有 Kernel -> Add: RedNaviNavi33P4.kext (Enabled=true)"

nvram = data.setdefault("NVRAM", {})
nadd = nvram.setdefault("Add", {})
boot_guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
bdict = nadd.setdefault(boot_guid, {})
orig_bootargs = bdict.get("boot-args", "")
if not isinstance(orig_bootargs, str):
    sys.exit("[ERROR] NVRAM -> Add 的 boot-args 必須為字串。")
tokens = orig_bootargs.split()
required = {req.split("=", 1)[0]: req for req in req_args}
present = set()
conflicts = []
for token in tokens:
    key = token.split("=", 1)[0]
    if key == "rednavi_ladder33":
        conflicts.append(f"{token}（與 Navi33P4 衝突）")
    if key in required:
        present.add(key)
        if token != required[key]:
            conflicts.append(f"{token}（需要 {required[key]}）")
if conflicts:
    sys.exit("[ERROR] 請先在 OpenCore 修正衝突的 boot-args：" + "、".join(conflicts))

added = [req for key, req in required.items() if key not in present]
tokens.extend(added)

if not anchor_enabled and check_anchor == "1":
    msg = "[ERROR] 目標 OpenCore 沒有啟用 AMFIAnchor.kext；請確認開機設定使用本機簽署的憑證。"
    if mode != "dry-run":
        sys.exit(msg)
    print(msg, file=sys.stderr)

new_bootargs = " ".join(tokens)
bdict["boot-args"] = new_bootargs

ndel = nvram.setdefault("Delete", {})
if not isinstance(ndel, dict):
    sys.exit("[ERROR] NVRAM -> Delete 必須為字典。")
del_list = ndel.setdefault(boot_guid, [])
if not isinstance(del_list, list):
    sys.exit("[ERROR] NVRAM -> Delete 的 boot-args 項目必須在陣列內。")
if "boot-args" not in del_list:
    del_list.append("boot-args")
    if mode != "check":
        print("[INFO] 於 NVRAM -> Delete 加入 boot-args，確保重開機時套用設定。")

csr = bdict.get("csr-active-config")
if isinstance(csr, (bytes, bytearray)) and len(csr) >= 1:
    csr_val = int.from_bytes(csr, "little")
    if (csr_val & 0x03) != 0x03:
        print(f"[WARN] csr-active-config 目前為 {csr.hex().upper()}，可能未同時停用 Kext Signing (0x01) 與 FS Protections (0x02)。請核對實驗機的開機設定。", file=sys.stderr)
else:
    print("[WARN] config.plist 未設定 csr-active-config。請核對實驗機的開機設定。", file=sys.stderr)

if mode == "check":
    sys.exit(0)

print(f"[INFO] {kext_action}")
if added:
    print(f"[INFO] 新增 boot-args：{' '.join(added)}")
else:
    print("[INFO] 所有必要 RedNavi boot-args 皆已存在。")

if mode == "dry-run":
    print(f"[DRY-RUN] 預計更新後的 boot-args：{new_bootargs}")
    sys.exit(0)

os.makedirs(os.path.dirname(backup_path), exist_ok=True)
shutil.copy2(cfg_path, backup_path)
print(f"[OK]   已備份原 config.plist -> {backup_path}")

fd, tmp_path = tempfile.mkstemp(prefix=".config.plist.", dir=os.path.dirname(cfg_path))
try:
    with os.fdopen(fd, "wb") as tf:
        plistlib.dump(data, tf, fmt=plistlib.FMT_XML, sort_keys=False)
    subprocess.check_call(["plutil", "-lint", tmp_path], stdout=subprocess.DEVNULL)
    os.chmod(tmp_path, os.stat(cfg_path).st_mode & 0o777 or 0o644)
    os.replace(tmp_path, cfg_path)
    print(f"[OK]   已寫入並驗證 {cfg_path}")
except Exception:
    if os.path.exists(tmp_path):
        os.unlink(tmp_path)
    shutil.copy2(backup_path, cfg_path)
    raise
PY
  then
    [ -z "$staged_efi" ] || rm -rf "$staged_efi"
    die "無法更新 OpenCore config.plist"
  fi

  [ "$py_mode" != "check" ] || return 0
  if [ "$py_mode" = "dry-run" ]; then
    say "[DRY-RUN] 預計複製 kexts/RedNaviNavi33P4.kext -> $kexts_dir/RedNaviNavi33P4.kext"
    return 0
  fi

  if [ -n "$old_efi" ] && ! mv "$efi_kext" "$old_efi"; then
    cp "$backup_dir/config.plist.$stamp" "$cfg"
    rm -rf "$staged_efi"
    die "無法備份原有 EFI kext"
  fi
  if ! mv "$staged_efi/RedNaviNavi33P4.kext" "$efi_kext"; then
    cp "$backup_dir/config.plist.$stamp" "$cfg"
    [ -z "$old_efi" ] || mv "$old_efi" "$efi_kext"
    rm -rf "$staged_efi"
    die "無法替換 EFI kext"
  fi
  rmdir "$staged_efi"
  ok "已複製 RedNaviNavi33P4.kext -> $efi_kext"
}

BACKUP_ROOT="$LIB_PREFIX/RedNavi/Backups"
EXT_DIR="$LIB_PREFIX/Extensions"
GPU_BUNDLES_DIR="$LIB_PREFIX/GPUBundles"
AUXKC_CHANGED=0
TMP_WORK=""
INSTALL_TRANSACTION=""
INSTALL_LOCK=""
cleanup() {
  if [ -n "$INSTALL_LOCK" ]; then
    rmdir "$INSTALL_LOCK" || true
  fi
  if [ -n "$TMP_WORK" ] && [ -d "$TMP_WORK" ]; then
    rm -rf "$TMP_WORK"
  fi
}
trap cleanup EXIT

bundle_cdhash() {
  codesign -d --verbose=4 "$1" 2>&1 | sed -n 's/^CDHash=//p'
}

# Record only completed /Library replacements. Names are local component basenames.
install_component() {
  local staged="$1" dest="$2"
  local name="${2##*/}" previous_hash=- installed_hash state=absent transaction_time
  local previous next_manifest
  COMPONENT_CHANGED=0
  if [ -z "$INSTALL_LOCK" ]; then
    mkdir "$BACKUP_ROOT/.update-lock" ||
      die "另一個 RedNavi 更新或還原正在執行：$BACKUP_ROOT/.update-lock"
    INSTALL_LOCK="$BACKUP_ROOT/.update-lock"
  fi
  [ ! -L "$dest" ] || die "驅動目標不可為符號連結：$dest"
  installed_hash=$(bundle_cdhash "$staged")
  [[ "$installed_hash" =~ ^[[:xdigit:]]{40}$ ]] || die "無法讀取已暫存的簽章：$staged"

  if [ -e "$dest" ]; then
    [ -d "$dest" ] || die "驅動目標不是套件目錄：$dest"
    previous_hash=$(bundle_cdhash "$dest") || die "舊元件無法驗證簽章，已保留原檔：$dest"
    codesign --verify --deep --strict "$dest" || die "舊元件簽章無效，無法保證安全還原：$dest"
    if [ "$previous_hash" = "$installed_hash" ] &&
       codesign --verify --deep --strict "$dest" >/dev/null 2>&1; then
      info "$name 已是相同版本且簽章有效，略過。"
      return 0
    fi
    [[ "$previous_hash" =~ ^[[:xdigit:]]{40}$ ]] || die "舊元件沒有有效的 CDHash：$dest"
    state=present
  fi

  if [ -z "$INSTALL_TRANSACTION" ]; then
    transaction_time=$(python3 -I -c 'import time; print(time.time_ns())')
    INSTALL_TRANSACTION=$(mktemp -d "$BACKUP_ROOT/install-$transaction_time.XXXXXXXX")
    : > "$INSTALL_TRANSACTION/changes.tsv"
    info "此次 /Library 安裝備份：$INSTALL_TRANSACTION"
  fi

  previous="$INSTALL_TRANSACTION/$name"
  next_manifest="$INSTALL_TRANSACTION/.changes.new"
  cp "$INSTALL_TRANSACTION/changes.tsv" "$next_manifest"
  printf '%s\t%s\t%s\t%s\n' "$name" "$state" "$installed_hash" "$previous_hash" >> "$next_manifest"
  if [ "$state" = present ]; then
    mv "$dest" "$previous"
  fi
  if ! mv "$staged" "$dest"; then
    [ "$state" != present ] || mv "$previous" "$dest"
    rm "$next_manifest"
    die "無法替換 $dest"
  fi
  if ! mv "$next_manifest" "$INSTALL_TRANSACTION/changes.tsv"; then
    mv "$dest" "$staged"
    [ "$state" != present ] || mv "$previous" "$dest"
    rm "$next_manifest"
    die "無法記錄安裝備份：$INSTALL_TRANSACTION"
  fi
  COMPONENT_CHANGED=1
  ok "已安裝 $dest"
}

# Check the requested EFI and sign the complete Metal bundle before live writes.
if [ -n "$EFI_PATH" ] && [ "$SKIP_KEXTS" -eq 0 ] && [ "$DRY_RUN" -eq 0 ]; then
  install_efi "$EFI_PATH" check
fi

if [ "$SKIP_METAL" -eq 0 ]; then
  if [ "$DRY_RUN" -eq 1 ]; then
    say "[DRY-RUN] 將簽署 MacOS/ 和 Resources/vk/ 內的 dylib、更新執行期雜湊並簽署外掛（模式：${EFFECTIVE_SIGN_MODE}）。"
    say "[DRY-RUN] 目標：$GPU_BUNDLES_DIR/RedNaviMTLDriver.bundle"
  else
    TMP_WORK=$(mktemp -d /private/tmp/rednavi-install.XXXXXX)
    STAGE_BUNDLE="$TMP_WORK/RedNaviMTLDriver.bundle"
    ditto --norsrc --noextattr --noqtn "$SCRIPT_DIR/bundles/RedNaviMTLDriver.bundle" "$STAGE_BUNDLE"

    MAC_DIR="$STAGE_BUNDLE/Contents/MacOS"
    VK_DIR="$STAGE_BUNDLE/Contents/Resources/vk"
    INFO_PLIST="$STAGE_BUNDLE/Contents/Info.plist"
    for item in "$MAC_DIR"/{librn_m2v,librn_targets,librn_vcn}.dylib \
                "$VK_DIR"/{libavcodec.62,libavutil.60,libvulkan.1,libvulkan_radeon}.dylib; do
      [ -s "$item" ] && [ ! -L "$item" ] || die "缺少有效的 Metal 相依函式庫：$item"
    done
    [ "$(plutil -extract RNMetalBackend raw -o - "$INFO_PLIST")" = "rn-m2v" ] ||
      die "Metal 外掛後端不是 rn-m2v"
    nested_code=("$VK_DIR"/*.dylib "$MAC_DIR"/*.dylib)
    for item in "${nested_code[@]}"; do
      [ -f "$item" ] && [ ! -L "$item" ] || die "Metal 函式庫必須為一般檔案：$item"
    done

    run_rcodesign() {
      "$RESOLVED_RCODESIGN" sign --timestamp-url none \
        --pem-file "$RESOLVED_CA/leaf.key.pem" \
        --pem-file "$RESOLVED_CA/leaf.cert.pem" \
        --pem-file "$RESOLVED_CA/intermediate.cert.pem" \
        --pem-file "$RESOLVED_CA/root.cert.pem" "$@"
    }
    [ "$(plutil -extract RNMetalRuntimeSHA256 raw -o - "$INFO_PLIST")" = \
      "$(/usr/bin/shasum -a 256 "$MAC_DIR/librn_m2v.dylib" | cut -d' ' -f1)" ] ||
      die "封裝內的 Metal 執行期雜湊不符"

    if [ "$EFFECTIVE_SIGN_MODE" = "anchor" ]; then
      openssl verify -CAfile "$RESOLVED_CA/root.cert.pem" \
        -untrusted "$RESOLVED_CA/intermediate.cert.pem" "$RESOLVED_CA/leaf.cert.pem" ||
        die "本機 AMFIAnchor 憑證鏈驗證失敗"
      for item in "${nested_code[@]}"; do
        run_rcodesign "$item" || die "rcodesign 簽署失敗：$item"
      done
    else
      for item in "${nested_code[@]}"; do
        codesign -f -s - --timestamp=none "$item"
      done
    fi

    runtime_hash=$(/usr/bin/shasum -a 256 "$MAC_DIR/librn_m2v.dylib" | cut -d' ' -f1)
    plutil -replace RNMetalRuntimeSHA256 -string "$runtime_hash" "$INFO_PLIST"
    if [ "$EFFECTIVE_SIGN_MODE" = "anchor" ]; then
      run_rcodesign --shallow --exclude 'Contents/**/*.dylib' "$STAGE_BUNDLE" ||
        die "rcodesign 外掛簽署失敗"
      for item in "${nested_code[@]}" "$STAGE_BUNDLE"; do
        chain=$(codesign -dvvv "$item" 2>&1 | grep '^Authority=') ||
          die "無法讀取簽署憑證：$item"
        [ "$(printf '%s\n' "$chain" | wc -l | tr -d ' ')" -eq 3 ] ||
          die "AMFIAnchor 簽署憑證鏈必須包含 leaf、intermediate 與 root：$item"
      done
    else
      codesign -f -s - --timestamp=none "$STAGE_BUNDLE"
    fi
    for item in "${nested_code[@]}"; do
      codesign --verify --strict "$item"
    done
    codesign --verify --deep --strict "$STAGE_BUNDLE"
    [ "$runtime_hash" = "$(/usr/bin/shasum -a 256 "$MAC_DIR/librn_m2v.dylib" | cut -d' ' -f1)" ] ||
      die "外掛簽署期間執行期函式庫已變更"
    if [ -z "$STAGE_ROOT" ]; then
      chown -R root:wheel "$STAGE_BUNDLE"
    fi
    ok "Metal 外掛及所有內層函式庫已簽署並通過驗證。"
  fi
fi

# 6. Install /Library/Extensions kexts (RedNaviFB, RedNaviAccel2).
if [ "$SKIP_KEXTS" -eq 0 ]; then
  if [ "$DRY_RUN" -eq 1 ]; then
    say "[DRY-RUN] 預計安裝 RedNaviFB.kext 與 RedNaviAccel2.kext -> $EXT_DIR/"
    [ "$SKIP_KMUTIL" -eq 0 ] && say "[DRY-RUN] 預計執行：kmutil install --update-all"
  else
    mkdir -p "$EXT_DIR" "$BACKUP_ROOT"
    [ -n "$TMP_WORK" ] || TMP_WORK=$(mktemp -d /private/tmp/rednavi-install.XXXXXX)
    for N in RedNaviFB RedNaviAccel2; do
      SRC="$SCRIPT_DIR/kexts/$N.kext"
      DST="$EXT_DIR/$N.kext"
      if [ -f "$DST/Contents/MacOS/$N" ] && \
         cmp -s "$SRC/Contents/MacOS/$N" "$DST/Contents/MacOS/$N" && \
         cmp -s "$SRC/Contents/Info.plist" "$DST/Contents/Info.plist" && \
         codesign --verify --strict "$DST" >/dev/null 2>&1; then
        ok "$N.kext 已是相同版本且簽章有效，略過。"
        continue
      fi
      STAGE_KEXT="$TMP_WORK/$N.kext"
      ditto "$SRC" "$STAGE_KEXT"
      xattr -cr "$STAGE_KEXT" 2>/dev/null || true
      if [ -z "$STAGE_ROOT" ]; then
        chown -R root:wheel "$STAGE_KEXT"
      fi
      chmod -R 755 "$STAGE_KEXT"
      chmod 644 "$STAGE_KEXT/Contents/Info.plist"
      if ! codesign --verify --strict "$STAGE_KEXT" >/dev/null 2>&1; then
        codesign -f -s - --timestamp=none "$STAGE_KEXT"
      fi
      install_component "$STAGE_KEXT" "$DST"
      if [ "$COMPONENT_CHANGED" -eq 1 ]; then
        AUXKC_CHANGED=1
      fi
    done

    if [ "$SKIP_KMUTIL" -eq 0 ]; then
      if [ "$AUXKC_CHANGED" -eq 1 ] || [ "$FORCE_KMUTIL" -eq 1 ] || \
         ! python3 -I "$SCRIPT_DIR/check-auxkc.py"; then
        info "正在重建 Auxiliary Kernel Collection (kmutil install --update-all)..."
        if ! kmutil install --update-all || ! python3 -I "$SCRIPT_DIR/check-auxkc.py"; then
          warn "請在「系統設定 > 隱私權與安全性」核准 kext（若出現提示），再執行安裝。"
          die "kext 已寫入磁碟，正式 AuxKC 尚未驗證。請勿重新開機。"
        fi
      fi
      ok "正式 AuxKC 內的 RedNaviFB 與 RedNaviAccel2 UUID 符合磁碟。"
    fi
  fi
fi

# Install the bundle only after its full signature and runtime digest pass.
if [ "$SKIP_METAL" -eq 0 ] && [ "$DRY_RUN" -eq 0 ]; then
  mkdir -p "$GPU_BUNDLES_DIR" "$BACKUP_ROOT"
  DST_BUNDLE="$GPU_BUNDLES_DIR/RedNaviMTLDriver.bundle"
  install_component "$STAGE_BUNDLE" "$DST_BUNDLE"
fi

# 8. Optional OpenCore EFI installation.
if [ -n "$EFI_PATH" ] && [ "$SKIP_KEXTS" -eq 0 ]; then
  if [ "$DRY_RUN" -eq 1 ]; then
    install_efi "$EFI_PATH" dry-run
  else
    install_efi "$EFI_PATH" apply
  fi
elif [ "$SKIP_KEXTS" -eq 0 ]; then
  say ""
  info "================ 重要：OpenCore EFI 手動設定 ================"
  say "RedNaviNavi33P4.kext 必須透過 OpenCore 注入（OSBundleRequired=Root）："
  say "  1. 掛載 EFI：diskutil list  ->  sudo diskutil mount diskXs1"
  say "  2. 複製 kexts/RedNaviNavi33P4.kext 到 EFI/OC/Kexts/"
  say "  3. 在 config.plist -> Kernel -> Add 新增並啟用："
  say "       Arch=x86_64, BundlePath=RedNaviNavi33P4.kext,"
  say "       ExecutablePath=Contents/MacOS/RedNaviNavi33P4,"
  say "       PlistPath=Contents/Info.plist, MinKernel=25.0.0, Enabled=true"
  say "  4. 在 NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 加入："
  say "       boot-args: $REQUIRED_BOOT_ARGS"
  say "     安裝 Metal 外掛前請啟用已設定本機憑證的 AMFIAnchor.kext。"
  say "     並確認 NVRAM -> Delete 內包含 boot-args。"
  say "============================================================="
fi

say ""
if [ "$DRY_RUN" -eq 1 ]; then
  if [ "$SKIP_METAL" -eq 0 ] && [ "$metal_preflight_blocked" -eq 1 ]; then
    die "安裝預覽發現缺少簽署條件。未寫入系統。"
  fi
  ok "安裝預覽完成。"
elif [ -n "$STAGE_ROOT" ]; then
  ok "已完成暫存安裝：$STAGE_ROOT"
else
  ok "安裝流程完成！"
  say "已安裝元件 UUID："
  [ "$SKIP_KEXTS" -eq 0 ] && dwarfdump -u "$EXT_DIR/RedNaviFB.kext/Contents/MacOS/RedNaviFB" "$EXT_DIR/RedNaviAccel2.kext/Contents/MacOS/RedNaviAccel2" 2>/dev/null || true
  [ "$SKIP_METAL" -eq 0 ] && dwarfdump -u "$GPU_BUNDLES_DIR/RedNaviMTLDriver.bundle/Contents/MacOS/RedNaviMTLDriver" 2>/dev/null || true
  say ""
  warn "請「重新開機」以載入新版驅動；切勿執行 killall WindowServer。"
  warn "請保留救援 EFI USB 以防首次開機異常。"
  say "重開機後可雙擊「檢查狀態.command」或執行 bash ./status.sh 驗證。"
fi
