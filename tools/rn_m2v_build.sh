#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Stage a matched pair of external plug-ins. Never replace the live GPU bundle.
set -euo pipefail
cd "$(dirname "$0")/.."
adapter=$(cd "${1:?missing rn-m2v checkout}" && pwd)
output=${2:?missing output directory}
sign=${3:-0}
case "$sign" in
    0) flags=(); verify=(--skip-codesign); current=unsigned ;;
    1) flags=(--sign); verify=(--require-anchor-ca); current=signed ;;
    *) echo 'RN_M2V_SIGN must be 0 or 1' >&2; exit 2 ;;
esac
mkdir -p "$output"
output=$(cd "$output" && pwd)
rm -f "$output/../.mtl-legacy-ready"
candidate=$(mktemp -d "$output/build.XXXXXXXX")
bash "$adapter/tools/build-display.sh" --output "$candidate" --vcn-root "$PWD" ${flags[@]+"${flags[@]}"}
(cd "$candidate" && shasum -a 256 -c SHA256SUMS)
python3 tools/rn_verify_navi33_deploy.py --bundle "$candidate/RedNaviMTLDriver.bundle" "${verify[@]}"
python3 -I "$adapter/tools/source_manifest.py" check "$candidate/source-manifest.json" "$PWD"
python3 - "$candidate" "$current" "${RN_M2V_DCN_TARGETS:-0}" <<'PY'
from pathlib import Path
import hashlib, json, os, plistlib, sys
root = Path(sys.argv[1])
source_hash = hashlib.sha256((root / "source-manifest.json").read_bytes()).hexdigest()
revision = None
for name in ("RedNaviMTLDriver", "RedNaviM2VDriver"):
    contents = root / (name + ".bundle") / "Contents"
    info = plistlib.loads((contents / "Info.plist").read_bytes())
    runtime = contents / "MacOS/librn_m2v.dylib"
    targets = name == "RedNaviMTLDriver" and sys.argv[3] == "1"
    if (info.get("CFBundleExecutable") != name or info.get("RNMetalBackend") != "rn-m2v"
            or info.get("RNMetalDCNTargets", False) is not targets
            or (contents / "MacOS/librn_targets.dylib").is_file() != targets
            or info.get("RNMetalSourceSHA256") != source_hash
            or info.get("RNVideoDecoder") is not (name == "RedNaviMTLDriver")
            or not runtime.is_file() or runtime.is_symlink()
            or hashlib.sha256(runtime.read_bytes()).hexdigest() != info.get("RNMetalRuntimeSHA256")):
        raise SystemExit(f"Invalid external runtime manifest in {name}")
    if revision is not None and info.get("RNMetal2VulkanRevision") != revision:
        raise SystemExit("The two external bundles have different upstream revisions")
    revision = info["RNMetal2VulkanRevision"]
    report = json.loads((root / (name + "-entries.json")).read_text())
    entries = report["entries"]
    if (report["driver"] != name or report["runtimeSHA256"] != info["RNMetalRuntimeSHA256"]
            or not entries or len({e["name"] for e in entries}) != len(entries)
            or len(entries) != info["RNMetalRuntimeExports"] or report["passed"] != len(entries)
            or report["exported"] != len(entries) or not report["imported"]
            or report["imported"] != sum(e["imported"] for e in entries)):
        raise SystemExit(f"Runtime coverage report does not match {name}")
coverage = json.loads((root / "metal-coverage.json").read_text())
if not coverage or not all(row.get("abiMatch") for row in coverage):
    raise SystemExit("Invalid Metal coverage report")
encoders = {"MTLComputeCommandEncoder", "MTLRenderCommandEncoder", "MTLBlitCommandEncoder",
            "MTLIndirectComputeCommand", "MTLIndirectRenderCommand"}
expected = {(r["protocol"], r["selector"]) for r in coverage if r["protocol"] in encoders}
checks = json.loads((root / "encoder-boundaries.json").read_text())
if (not expected or len(checks) != len(expected)
        or {(r["protocol"], r["selector"]) for r in checks} != expected):
    raise SystemExit("Encoder coverage does not match the Metal protocol inventory")
link = root.parent / sys.argv[2]
if link.exists() and not link.is_symlink():
    raise SystemExit(f"Refusing to replace a non-link at {link}")
tmp = root.parent / (root.name + ".link")
tmp.symlink_to(root.name, target_is_directory=True)
os.replace(tmp, link)
print(f"Verified {link}/RedNaviMTLDriver.bundle")
PY
