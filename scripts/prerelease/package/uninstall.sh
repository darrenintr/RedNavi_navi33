#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# Safe uninstaller / backup restorer for RedNavi macOS Tahoe RX 7600 prebuilt driver.

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
LIB_PREFIX="/Library"
STAGE_ROOT=""
EFI_PATH=""
RESTORE_LATEST=0
NO_BACKUP=0
SKIP_KMUTIL=0
DRY_RUN=0
REMOVE_BOOT_ARGS=0

info() { printf '[INFO] %s\n' "$*"; }
ok()   { printf '[OK]   %s\n' "$*"; }
warn() { printf '[WARN] %s\n' "$*" >&2; }
die()  { printf '[ERROR] %s\n' "$*" >&2; exit 1; }

usage() {
  cat <<'EOF'
用法：sudo bash ./uninstall.sh [選項]

選項：
  --efi <路徑>           同時備份 OpenCore 設定並停用其中的 RedNaviNavi33P4.kext
  --remove-boot-args     搭配 --efi：一併移除 rednavi_* boot-args（保留 agdpmod=pikera、amfi=0x80 等其他參數）
  --restore-latest       依最新一次安裝備份還原 /Library 元件（包含移除該次新裝元件）
  --no-backup            移除前不另行備份到 /Library/RedNavi/Backups
  --dry-run              只顯示將執行的動作，不修改系統
  --stage-root <目錄>    測試用途：改用暫存 /Library 根目錄（需搭配 --skip-kmutil）
  --skip-kmutil          測試用途：略過執行 kmutil install --update-all
  -h, --help             顯示此說明
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --efi)              [ $# -ge 2 ] || die "--efi 需要路徑參數"; EFI_PATH="$2"; shift 2 ;;
    --remove-boot-args) REMOVE_BOOT_ARGS=1; shift ;;
    --restore-latest)   RESTORE_LATEST=1; shift ;;
    --no-backup)        NO_BACKUP=1; shift ;;
    --dry-run)          DRY_RUN=1; shift ;;
    --stage-root)       [ $# -ge 2 ] || die "--stage-root 需要目錄參數"; STAGE_ROOT="$2"; shift 2 ;;
    --skip-kmutil)      SKIP_KMUTIL=1; shift ;;
    -h|--help)          usage; exit 0 ;;
    *)                  die "未知參數：$1" ;;
  esac
done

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
fi

if [ "$DRY_RUN" -eq 0 ] && [ -z "$STAGE_ROOT" ] && [ "$(id -u)" -ne 0 ]; then
  die "請使用 sudo 執行：sudo bash \"$0\" $*"
fi
if [ "$DRY_RUN" -eq 0 ] && [ -z "$STAGE_ROOT" ]; then
  [ "$SKIP_KMUTIL" -eq 0 ] || die "正式解除安裝或還原不可略過 AuxKC 更新。"
  [ -f "$SCRIPT_DIR/check-auxkc.py" ] || die "缺少 check-auxkc.py，請確認解壓縮是否完整。"
fi

if [ "$RESTORE_LATEST" -eq 1 ] && [ -n "$EFI_PATH" ]; then
  die "還原 /Library 備份請單獨使用 --restore-latest。EFI 請另由 OC/RedNavi-Backups 還原。"
fi

OC_DIR=""
if [ -n "$EFI_PATH" ]; then
  if [ -f "$EFI_PATH/OC/config.plist" ]; then
    OC_DIR="$EFI_PATH/OC"
  elif [ -f "$EFI_PATH/EFI/OC/config.plist" ]; then
    OC_DIR="$EFI_PATH/EFI/OC"
  else
    die "在 $EFI_PATH 找不到 OC/config.plist"
  fi
  OC_DIR=$(cd "$OC_DIR" && pwd -P)
  if [ -n "$STAGE_ROOT" ] && [ "$DRY_RUN" -eq 0 ]; then
    case "$OC_DIR/" in
      "$STAGE_ROOT/"*) ;;
      *) die "OpenCore 目錄位於暫存目錄之外：$OC_DIR" ;;
    esac
    for path in "$OC_DIR/config.plist" "$OC_DIR/RedNavi-Backups"; do
      [ ! -L "$path" ] || die "暫存 EFI 目標不可為符號連結：$path"
    done
  fi
  plutil -lint "$OC_DIR/config.plist" || die "OpenCore config.plist 無效"
fi

STAMP=$(date '+%Y%m%d-%H%M%S')
BACKUP_ROOT="$LIB_PREFIX/RedNavi/Backups"
EXT_DIR="$LIB_PREFIX/Extensions"
GPU_BUNDLES_DIR="$LIB_PREFIX/GPUBundles"
AUXKC_CHANGED=0

resolve_destination() {
  case "$1" in
    RedNaviFB.kext|RedNaviAccel2.kext) printf '%s/%s\n' "$EXT_DIR" "$1" ;;
    RedNaviMTLDriver.bundle) printf '%s/%s\n' "$GPU_BUNDLES_DIR" "$1" ;;
    *) return 1 ;;
  esac
}

bundle_matches() {
  local bundle="$1" actual_hash
  [ -d "$bundle" ] && [ ! -L "$bundle" ] || return 1
  codesign --verify --deep --strict "$bundle" || return 1
  actual_hash=$(codesign -d --verbose=4 "$bundle" 2>&1 | sed -n 's/^CDHash=//p') || return 1
  [ "$actual_hash" = "$2" ]
}

check_bundle() {
  bundle_matches "$1" "$2" || die "套件無效或簽章與安裝備份不符：$1"
}

restore_lock=""
lock_updates() {
  if [ -z "$restore_lock" ]; then
    local lock="$BACKUP_ROOT/.update-lock"
    mkdir -p "$BACKUP_ROOT"
    mkdir "$lock" || die "另一個 RedNavi 更新或還原正在執行：$lock"
    restore_lock="$lock"
    trap 'rmdir "$restore_lock" || true' EXIT
  fi
}

if [ "$RESTORE_LATEST" -eq 1 ]; then
  [ -d "$BACKUP_ROOT" ] || die "找不到備份目錄：$BACKUP_ROOT"
  if [ "$DRY_RUN" -eq 0 ]; then
    lock_updates
  fi

  transaction=""
  for candidate in "$BACKUP_ROOT"/install-*; do
    [[ "${candidate##*/}" =~ ^install-[0-9]{19}\.[[:alnum:]]{8}$ ]] || continue
    [ -d "$candidate" ] && [ ! -L "$candidate" ] || continue
    if [ -s "$candidate/changes.tsv" ] || [ -e "$candidate/.changes.new" ]; then
      transaction="$candidate"
    fi
  done
  [ -n "$transaction" ] || die "找不到可以按次還原的安裝備份。舊版獨立備份仍保留於 ${BACKUP_ROOT}。"
  for state_file in .changes.new restoring; do
    [ ! -e "$transaction/$state_file" ] && [ ! -L "$transaction/$state_file" ] ||
      die "此次安裝或還原曾中斷，請先檢查備份：$transaction"
  done
  [ -f "$transaction/changes.tsv" ] && [ ! -L "$transaction/changes.tsv" ] ||
    die "安裝備份清單無效：$transaction"
  [ ! -e "$transaction/restored" ] && [ ! -L "$transaction/restored" ] ||
    die "最新的安裝已還原：$transaction"

  components=()
  states=()
  installed_hashes=()
  previous_hashes=()
  seen='|'
  tab=$'\t'
  while IFS= read -r line || [ -n "$line" ]; do
    IFS="$tab" read -r name state installed_hash previous_hash <<< "$line"
    [ "$line" = "$name$tab$state$tab$installed_hash$tab$previous_hash" ] ||
      die "安裝備份清單格式無效：$transaction"
    dst=$(resolve_destination "$name") || die "安裝備份清單包含未知元件：$name"
    case "$seen" in *"|$name|"*) die "安裝備份清單有重複元件：$name" ;; esac
    seen="$seen$name|"
    [[ "$installed_hash" =~ ^[[:xdigit:]]{40}$ ]] || die "安裝簽章雜湊無效：$name"
    case "$state" in
      present)
        [[ "$previous_hash" =~ ^[[:xdigit:]]{40}$ ]] || die "無法驗證先前的備份：$name"
        check_bundle "$transaction/$name" "$previous_hash"
        ;;
      absent)
        [ "$previous_hash" = '-' ] && [ ! -e "$transaction/$name" ] && [ ! -L "$transaction/$name" ] ||
          die "原先未安裝的元件不應出現在備份中：$name"
        ;;
      *) die "備份狀態無效：$name" ;;
    esac
    check_bundle "$dst" "$installed_hash"
    components+=("$name")
    states+=("$state")
    installed_hashes+=("$installed_hash")
    previous_hashes+=("$previous_hash")
  done < "$transaction/changes.tsv"
  info "還原此次 /Library 安裝：$transaction"

  if [ "$DRY_RUN" -eq 1 ]; then
    for i in "${!components[@]}"; do
      if [ "${states[i]}" = present ]; then
        printf '[DRY-RUN] 預計還原 %s\n' "${components[i]}"
      else
        printf '[DRY-RUN] 預計移除該次新安裝的 %s\n' "${components[i]}"
      fi
    done
  else
    rollback=$(mktemp -d "$transaction/rollback.XXXXXXXX")
    mkdir "$rollback/previous" "$rollback/replaced"
    for i in "${!components[@]}"; do
      if [ "${states[i]}" = present ]; then
        name="${components[i]}"
        ditto --noqtn "$transaction/$name" "$rollback/previous/$name"
        check_bundle "$rollback/previous/$name" "${previous_hashes[i]}"
      fi
    done

    printf '%s\n' "$rollback" > "$transaction/restoring"
    undo_restore() {
      local item path failed=0
      for item in "${components[@]}"; do
        [ -d "$rollback/replaced/$item" ] || continue
        path=$(resolve_destination "$item")
        if [ -e "$path" ] && ! mv "$path" "$rollback/previous/$item"; then
          failed=1
          continue
        fi
        mv "$rollback/replaced/$item" "$path" || failed=1
      done
      if [ "$failed" -eq 0 ]; then
        rm "$transaction/restoring"
      else
        warn "原狀還原不完整，保留備份：$rollback"
      fi
    }

    for i in "${!components[@]}"; do
      name="${components[i]}"
      dst=$(resolve_destination "$name")
      if ! bundle_matches "$dst" "${installed_hashes[i]}"; then
        undo_restore
        die "還原期間套件已變更：$dst"
      fi
      if ! mv "$dst" "$rollback/replaced/$name"; then
        undo_restore
        die "無法保留目前的套件：$dst"
      fi
      if [ "${states[i]}" = present ] && ! mv "$rollback/previous/$name" "$dst"; then
        undo_restore
        die "無法還原：$dst"
      fi
      if [[ "$name" == *.kext ]]; then
        AUXKC_CHANGED=1
      fi
    done
    if ! mv "$transaction/restoring" "$transaction/restored"; then
      undo_restore
      die "無法記錄已還原狀態：$transaction"
    fi
    ok "還原完成。已保留還原前套件：$rollback/replaced"
  fi
else
  for item in "$EXT_DIR/RedNaviFB.kext:RedNaviFB:kext" \
              "$EXT_DIR/RedNaviAccel2.kext:RedNaviAccel2:kext" \
              "$GPU_BUNDLES_DIR/RedNaviMTLDriver.bundle:RedNaviMTLDriver:bundle"; do
    dst="${item%%:*}"
    rest="${item#*:}"
    name="${rest%%:*}"
    ext="${rest#*:}"
    if [ ! -e "$dst" ]; then
      info "未安裝 ${dst}，略過。"
      continue
    fi
    if [ "$DRY_RUN" -eq 1 ]; then
      printf '[DRY-RUN] 預計移除 %s\n' "$dst"
      continue
    fi
    lock_updates
    if [ "$NO_BACKUP" -eq 0 ]; then
      bk="$BACKUP_ROOT/${name}-removed-${STAMP}.${ext}"
      [ ! -e "$bk" ] && [ ! -L "$bk" ] || die "備份名稱已存在：$bk"
      mv "$dst" "$bk"
      ok "已移至備份：$bk"
    else
      rm -rf "$dst"
      ok "已移除：$dst"
    fi
    [ "$ext" = "kext" ] && AUXKC_CHANGED=1
  done
fi

if [ "$DRY_RUN" -eq 0 ] && [ "$SKIP_KMUTIL" -eq 0 ]; then
  if [ "$AUXKC_CHANGED" -eq 1 ] || ! python3 -I "$SCRIPT_DIR/check-auxkc.py" --allow-missing; then
    info "正在重建 Auxiliary Kernel Collection (kmutil install --update-all)..."
    if ! kmutil install --update-all || ! python3 -I "$SCRIPT_DIR/check-auxkc.py" --allow-missing; then
      warn "請在「系統設定 > 隱私權與安全性」核准 kext（若出現提示），再執行解除安裝或還原。"
      die "磁碟檔案已更新，正式 AuxKC 尚未驗證。請勿重新開機。"
    fi
  fi
  ok "正式 AuxKC 內的 RedNaviFB 與 RedNaviAccel2 狀態符合磁碟。"
fi

if [ -n "$OC_DIR" ]; then
  CFG="$OC_DIR/config.plist"
  PY_MODE="apply"
  [ "$DRY_RUN" -eq 1 ] && PY_MODE="dry-run"
  python3 -I - "$CFG" "$REMOVE_BOOT_ARGS" "$PY_MODE" "$OC_DIR/RedNavi-Backups/config.plist.uninstall-$STAMP" <<'PY'
import os, plistlib, shutil, subprocess, sys, tempfile

cfg_path, rem_args_s, mode, backup_path = sys.argv[1:5]
rem_args = (rem_args_s == "1")

with open(cfg_path, "rb") as fp:
    data = plistlib.load(fp)

add_list = data.get("Kernel", {}).get("Add", [])
changed = False
for item in add_list:
    if isinstance(item, dict) and item.get("BundlePath") == "RedNaviNavi33P4.kext":
        if item.get("Enabled"):
            item["Enabled"] = False
            changed = True
            print("[INFO] 已停用 Kernel -> Add: RedNaviNavi33P4.kext")

if rem_args:
    boot_guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
    nvram = data.get("NVRAM", {})
    bdict = nvram.get("Add", {}).get(boot_guid, {})
    if isinstance(bdict, dict) and "boot-args" in bdict:
        if not isinstance(bdict["boot-args"], str):
            sys.exit("[ERROR] NVRAM -> Add 的 boot-args 必須為字串。")
        old = bdict["boot-args"].split()
        new = [t for t in old if not t.split("=", 1)[0].startswith("rednavi_") and not t.startswith("rnsmu=")]
        if new != old:
            bdict["boot-args"] = " ".join(new)
            changed = True
            print(f"[INFO] 已移除 rednavi_* boot-args，保留：{' '.join(new)}")

        ndel = nvram.setdefault("Delete", {})
        if not isinstance(ndel, dict):
            sys.exit("[ERROR] NVRAM -> Delete 必須為字典。")
        del_list = ndel.setdefault(boot_guid, [])
        if not isinstance(del_list, list):
            sys.exit("[ERROR] NVRAM -> Delete 的 boot-args 項目必須在陣列內。")
        if "boot-args" not in del_list:
            del_list.append("boot-args")
            changed = True
            print("[INFO] 於 NVRAM -> Delete 加入 boot-args，確保重開機時套用設定。")

if not changed:
    print("[INFO] config.plist 無需變更。")
    sys.exit(0)
if mode == "dry-run":
    print("[DRY-RUN] 將備份並更新 config.plist")
    sys.exit(0)

os.makedirs(os.path.dirname(backup_path), exist_ok=True)
shutil.copy2(cfg_path, backup_path)
fd, tmp_path = tempfile.mkstemp(prefix=".config.plist.", dir=os.path.dirname(cfg_path))
try:
    with os.fdopen(fd, "wb") as tf:
        plistlib.dump(data, tf, fmt=plistlib.FMT_XML, sort_keys=False)
    subprocess.check_call(["plutil", "-lint", tmp_path], stdout=subprocess.DEVNULL)
    os.chmod(tmp_path, os.stat(cfg_path).st_mode & 0o777 or 0o644)
    os.replace(tmp_path, cfg_path)
    print(f"[OK]   已更新 {cfg_path}（備份：{backup_path}）")
except Exception:
    if os.path.exists(tmp_path):
        os.unlink(tmp_path)
    shutil.copy2(backup_path, cfg_path)
    raise
PY
else
  info "若也要停用 EFI 內的 RedNaviNavi33P4.kext，請將 config.plist 中的 Enabled 設為 false 或移除該 kext（或重新執行加上 --efi /Volumes/EFI）。"
fi

if [ "$DRY_RUN" -eq 1 ]; then
  ok "解除安裝預覽完成。"
elif [ -n "$STAGE_ROOT" ]; then
  ok "已完成暫存操作：$STAGE_ROOT"
else
  ok "完成。請重新開機生效。"
fi
