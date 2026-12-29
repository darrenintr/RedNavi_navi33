#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Verify the packaged prerelease and exercise its installer on a disposable tree.
set -euo pipefail

fail() { echo "ERROR: $*" >&2; exit 1; }

[ "$#" -eq 2 ] || fail "Usage: $0 OUTPUT_DIR PACKAGE_BASENAME"
[[ "$2" =~ ^[a-zA-Z0-9][a-zA-Z0-9._-]*$ ]] || fail "Invalid package basename: $2"
[ "$(id -u)" -ne 0 ] || fail "Run archive verification as an unprivileged user."
output=$(cd "$1" && pwd -P)
package=$2
driver=$(cd "$(dirname "$0")/../.." && pwd -P)
temp_parent="${RUNNER_TEMP:-${TMPDIR:-/tmp}}"
scratch=$(mktemp -d "$temp_parent/rednavi-verify.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT
export COPYFILE_DISABLE=1

verify_checksums() {
  python3 -I - "$@" <<'PY'
from pathlib import Path
import re
import subprocess
import sys

root = Path(sys.argv[1])
expected = set(sys.argv[2:])
if not expected:
    expected = {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()}
    expected.discard("SHA256SUMS")
manifest = root / "SHA256SUMS"
names = []
for line in manifest.read_text(encoding="utf-8").splitlines():
    match = re.fullmatch(r"[0-9a-f]{64}  (.+)", line)
    if not match or any(part in ("", ".", "..") for part in match[1].split("/")):
        sys.exit(f"{manifest}: invalid checksum entry")
    names.append(match[1])
if not expected or len(names) != len(expected) or set(names) != expected:
    sys.exit(f"{manifest}: checksum entries do not match the expected file inventory")
result = subprocess.run(["/usr/bin/shasum", "-a", "256", "-c", "SHA256SUMS"],
                        cwd=root, text=True, stdout=subprocess.PIPE)
if result.returncode:
    print(result.stdout, file=sys.stderr)
    sys.exit(f"{manifest}: checksum verification failed")
print(f"Verified {len(names)} checksums in {root.name}", flush=True)
PY
}

verify_checksums "$output" "$package.zip" "$package-sources.tar.gz"
# Validate member names and types before using the platform archive extractors.
python3 -I - "$output" "$package" <<'PY'
from pathlib import Path
import stat
import sys
import tarfile
import zipfile

output, package = Path(sys.argv[1]), sys.argv[2]

def verify_members(members, top):
    seen = set()
    for name, mode, is_dir, is_file in members:
        path = name.rstrip("/") if is_dir else name
        parts = path.split("/")
        if (parts[0] != top or any(part in ("", ".", "..") for part in parts)
                or "\\" in path or any(ord(char) < 32 for char in path)
                or (len(parts) == 1 and not is_dir) or path in seen):
            sys.exit(f"Invalid or duplicate archive member: {name!r}")
        if not (is_dir or is_file) or mode & 0o7022:
            sys.exit(f"Invalid archive member type or permissions: {name!r}")
        if any(part.lower() == "amfianchor.kext" or part.lower().endswith(
                (".key", ".pem", ".p12", ".pfx")) for part in parts):
            sys.exit(f"Signing material in the portable archive: {name!r}")
        seen.add(path)
    if f"{top}/SHA256SUMS" not in seen:
        sys.exit(f"{top}: missing inner checksum manifest")

with zipfile.ZipFile(output / f"{package}.zip") as binary:
    verify_members(
        ((file.filename, file.external_attr >> 16, stat.S_ISDIR(file.external_attr >> 16),
          stat.S_ISREG(file.external_attr >> 16)) for file in binary.infolist()),
        package,
    )
with tarfile.open(output / f"{package}-sources.tar.gz", "r:gz") as sources:
    verify_members(((file.name, file.mode, file.isdir(), file.isfile()) for file in sources),
                   f"{package}-sources")
PY

ditto -x -k "$output/$package.zip" "$scratch"
tar -xzf "$output/$package-sources.tar.gz" -C "$scratch"
payload="$scratch/$package"
verify_checksums "$payload"
verify_checksums "$scratch/$package-sources"

verify_adhoc() {
  local path="$1" details
  shift
  codesign --verify --strict --deep "$path"
  details=$(codesign -d --verbose=4 "$@" "$path" 2>&1)
  grep -Fxq 'Signature=adhoc' <<< "$details" || fail "Expected an ad hoc signature: $path"
  if grep -q '^Authority=' <<< "$details"; then fail "Unexpected signing authority: $path"; fi
}

verify_binary() {
  local architecture architectures
  [ -f "$1" ] && [ -x "$1" ] || fail "Missing or non-executable binary: $1"
  lipo "$1" -verify_arch x86_64 || fail "Missing x86_64 slice: $1"
  architectures=$(lipo "$1" -archs)
  for architecture in $architectures; do
    verify_adhoc "$1" --arch "$architecture"
  done
}

cd "$payload"
bundle=bundles/RedNaviMTLDriver.bundle
p4=kexts/RedNaviNavi33P4.kext
for name in RedNaviNavi33P4 RedNaviFB RedNaviAccel2; do
  verify_adhoc "kexts/$name.kext"
  verify_binary "kexts/$name.kext/Contents/MacOS/$name"
done
verify_adhoc "$bundle"
verify_binary "$bundle/Contents/MacOS/RedNaviMTLDriver"
for binary in "$bundle"/Contents/{MacOS,Resources/vk}/*.dylib tools/{mtl_probe,rn_smu_metrics}; do
  verify_binary "$binary"
done
for script in install.sh uninstall.sh status.sh '安裝 RedNavi.command' '檢查狀態.command' '解除安裝 RedNavi.command'; do
  [ -x "$script" ] || fail "Missing executable install or status script: $script"
  /bin/bash -n "$script"
done
[ -s licenses/LICENSE.amdgpu ] || fail "Missing AMD firmware notice."
python3 -I - check-auxkc.py <<'PY'
from pathlib import Path
import sys

script = Path(sys.argv[1])
compile(script.read_bytes(), str(script), "exec")
PY
verifier="$driver/tools/rn_verify_navi33_deploy.py"
python3 -I "$verifier" --kext "$p4" --bundle "$bundle"

# Exercise archive copies only. The fake Library and OpenCore paths share a
# disposable stage root and kernel collection and GPU operations are disabled.
stage="$scratch/stage"
efi="$stage/EFI"
config="$efi/OC/config.plist"
mkdir -p "$efi/OC/Kexts"
python3 -I - "$config" <<'PY'
from pathlib import Path
import plistlib
import sys

guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
config = {
    "Kernel": {"Add": [{"BundlePath": "AMFIAnchor.kext", "Enabled": True}]},
    "NVRAM": {"Add": {guid: {"boot-args": "-v keepsetting=1",
                            "csr-active-config": bytes.fromhex("FF0F0000")}}},
}
Path(sys.argv[1]).write_bytes(plistlib.dumps(config))
PY
cp "$config" "$scratch/original-config.plist"
stage_args=(--stage-root "$stage" --skip-kmutil)
install=(/bin/bash ./install.sh "${stage_args[@]}" --skip-gpu-check --allow-other-macos
         --sign-mode adhoc --no-prompt --efi "$efi")
"${install[@]}" --dry-run
[ ! -e "$stage/Library" ] && [ ! -e "$efi/OC/Kexts/RedNaviNavi33P4.kext" ] ||
  fail "Dry-run wrote staged driver files."
cmp "$config" "$scratch/original-config.plist"

"${install[@]}"
installed_p4="$efi/OC/Kexts/RedNaviNavi33P4.kext"
installed_metal="$stage/Library/GPUBundles/RedNaviMTLDriver.bundle"
extensions="$stage/Library/Extensions"
python3 -I "$verifier" --kext "$installed_p4" --bundle "$installed_metal" --config-plist "$config"
verify_adhoc "$extensions/RedNaviFB.kext"
verify_adhoc "$extensions/RedNaviAccel2.kext"
python3 -I - "$config" <<'PY'
from pathlib import Path
import plistlib
import sys

guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
config = plistlib.loads(Path(sys.argv[1]).read_bytes())
args = set(config["NVRAM"]["Add"][guid]["boot-args"].split())
assert {"-v", "keepsetting=1", "rednavi_navi33_unsafe_p4=1", "rednavi_accel2=3",
        "rednavi_mtl_gate=2"} <= args
assert "boot-args" in config["NVRAM"]["Delete"][guid]
assert sum(entry["BundlePath"] == "RedNaviNavi33P4.kext" and entry["Enabled"]
           for entry in config["Kernel"]["Add"]) == 1
PY

uninstall=(/bin/bash ./uninstall.sh "${stage_args[@]}")
"${uninstall[@]}" --restore-latest --dry-run
[ -d "$extensions/RedNaviFB.kext" ] && [ -d "$extensions/RedNaviAccel2.kext" ] &&
  [ -d "$installed_metal" ] || fail "Restore preview removed staged driver files."
"${uninstall[@]}" --restore-latest
for path in "$extensions/RedNaviFB.kext" "$extensions/RedNaviAccel2.kext" "$installed_metal"; do
  [ ! -e "$path" ] || fail "Restore left a component that was absent before installation: $path"
done
if "${uninstall[@]}" --restore-latest; then
  fail "A second restore of the same installation unexpectedly succeeded."
fi

"${uninstall[@]}" --efi "$efi" --remove-boot-args
python3 -I - "$config" <<'PY'
from pathlib import Path
import plistlib
import sys

guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
config = plistlib.loads(Path(sys.argv[1]).read_bytes())
args = config["NVRAM"]["Add"][guid]["boot-args"].split()
assert {"-v", "keepsetting=1"} <= set(args)
assert not any(arg.startswith("rednavi_") for arg in args)
assert "boot-args" in config["NVRAM"]["Delete"][guid]
assert not any(entry["BundlePath"] == "RedNaviNavi33P4.kext" and entry["Enabled"]
               for entry in config["Kernel"]["Add"])
PY
echo "Verified archive checksums, ad hoc x86_64 payloads, staged installation, and restore."
