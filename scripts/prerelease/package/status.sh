#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# Read-only diagnostics for RedNavi macOS Tahoe RX 7600 installation.

set -u
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)

echo "=== 系統資訊 ==="
echo "macOS: $(sw_vers -productVersion 2>/dev/null) ($(sw_vers -buildVersion 2>/dev/null))"
echo "Kernel: $(uname -r) / $(uname -m)"
echo ""

echo "=== AMD PCI 裝置 ==="
python3 -I - <<'PY'
import plistlib, subprocess
try:
    raw = subprocess.check_output(["ioreg", "-a", "-r", "-c", "IOPCIDevice"], stderr=subprocess.DEVNULL)
    items = plistlib.loads(raw)
    found = False
    def walk(nodes):
        global found
        for it in nodes:
            if not isinstance(it, dict):
                continue
            vid, did = it.get("vendor-id"), it.get("device-id")
            if isinstance(vid, (bytes, bytearray)) and len(vid) >= 2 and isinstance(did, (bytes, bytearray)) and len(did) >= 2:
                v, d = int.from_bytes(vid[:2], "little"), int.from_bytes(did[:2], "little")
                cc = it.get("class-code")
                is_gpu = isinstance(cc, (bytes, bytearray)) and len(cc) >= 3 and cc[2] == 0x03
                if v == 0x1002 and is_gpu:
                    found = True
                    model = it.get("model", b"")
                    if isinstance(model, (bytes, bytearray)):
                        model = model.rstrip(b"\x00").decode("utf-8", "ignore")
                    print(f"  {v:04x}:{d:04x}  node={it.get('IORegistryEntryName', '')}  IOName={it.get('IOName', '')}  model={model}")
            children = it.get("IORegistryEntryChildren")
            if isinstance(children, list):
                walk(children)
    walk(items)
    if not found:
        print("  (未偵測到 AMD GPU)")
except Exception as e:
    print(f"  無法讀取：{e}")
PY
echo ""

echo "=== SIP / AMFI / boot-args ==="
csrutil status 2>/dev/null | sed 's/^/  /'
echo "  boot-args: $(sysctl -n kern.bootargs 2>/dev/null || echo '(無法讀取)')"
if kmutil showloaded --list-only 2>/dev/null | grep -q 'org\.b00t0x\.AMFIAnchor'; then
  echo "  AMFIAnchor: 已載入"
else
  echo "  AMFIAnchor: 未載入"
fi
echo ""

echo "=== 已載入的 RedNavi kext ==="
kmutil showloaded 2>/dev/null | grep -i rednavi || echo "  (目前未載入任何 RedNavi kext)"
echo ""

echo "=== 磁碟安裝狀態 ==="
for k in RedNaviFB RedNaviAccel2; do
  p="/Library/Extensions/$k.kext"
  if [ -d "$p" ]; then
    ver=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$p/Contents/Info.plist" 2>/dev/null || echo "?")
    uuid=$(dwarfdump -u "$p/Contents/MacOS/$k" 2>/dev/null | awk '{print $2}' || echo "?")
    cs=$(codesign --verify --strict "$p" 2>/dev/null && echo "OK" || echo "INVALID")
    echo "  $k.kext: v$ver | UUID=$uuid | codesign=$cs"
  else
    echo "  $k.kext: 未安裝"
  fi
done

B="/Library/GPUBundles/RedNaviMTLDriver.bundle"
if [ -d "$B" ]; then
  ver=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$B/Contents/Info.plist" 2>/dev/null || echo "?")
  uuid=$(dwarfdump -u "$B/Contents/MacOS/RedNaviMTLDriver" 2>/dev/null | awk '{print $2}' || echo "?")
  cs=$(codesign --verify --deep --strict "$B" 2>/dev/null && echo "OK" || echo "INVALID")
  sig=$(codesign -dvvv "$B" 2>&1 | grep -E '^Signature=|^Authority=' | tr '\n' ' ' || true)
  echo "  RedNaviMTLDriver.bundle: v$ver | UUID=$uuid | codesign=$cs"
  echo "    簽署：$sig"
  if [ -f "$B/Contents/MacOS/librn_m2v.dylib" ]; then
    expected=$(plutil -extract RNMetalRuntimeSHA256 raw -o - "$B/Contents/Info.plist" 2>/dev/null)
    actual=$(/usr/bin/shasum -a 256 "$B/Contents/MacOS/librn_m2v.dylib" | cut -d' ' -f1)
    if [ -n "$expected" ] && [ "$expected" = "$actual" ]; then
      echo "    rn-m2v 執行期 SHA-256：OK"
    else
      echo "    rn-m2v 執行期 SHA-256：INVALID"
    fi
  fi
else
  echo "  RedNaviMTLDriver.bundle: 未安裝"
fi
echo ""

echo "=== /Users/Shared/rednavi-* 設定檔 ==="
ls -1d /Users/Shared/rednavi-* 2>/dev/null || echo "  (無)"
echo ""

echo "=== Metal 裝置探測 (mtl_probe) ==="
if [ -x "$SCRIPT_DIR/tools/mtl_probe" ]; then
  "$SCRIPT_DIR/tools/mtl_probe" 2>&1 | sed 's/^/  /'
else
  echo "  (找不到 tools/mtl_probe)"
fi
