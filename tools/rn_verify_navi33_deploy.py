#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Fail-closed verifier for Navi 33 P4 kext, Metal bundle, and OpenCore config.plist."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys

NVRAM_BOOT_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
PRIVATE_KEY_SUFFIXES = (".key", ".pem", ".p12", ".pfx")
RLC_AUTOLOAD_BINARY_MARKER = b"RedNavi: native SMU setup"
ROOT_CA_AUTHORITY = "Authority=RedNavi Local Root CA"
ACCEL2_ID = "org.rednavi.RedNaviAccel2"
ACCEL2_DISK = "/Library/Extensions/RedNaviAccel2.kext/Contents/MacOS/RedNaviAccel2"
AUXKC = "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
UUID_COMMANDS = {
    "disk": ["/usr/bin/xcrun", "dwarfdump", "--uuid", ACCEL2_DISK],
    "auxkc": ["/usr/bin/kmutil", "inspect", "-V", "release", "--no-variant-extension",
              "-A", AUXKC, "--show-kext-uuids"],
    "loaded": ["/usr/bin/kmutil", "showloaded", "--list-only"],
}
UUID = r"[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}"


def capture_accel2():
    """Read-only, explicitly requested on the Mac. Keep only the relevant rows."""
    if sys.platform != "darwin":
        raise ValueError("--capture-accel2 requires macOS")
    evidence = {"schema": 1}
    for layer, argv in UUID_COMMANDS.items():
        p = subprocess.run(argv, capture_output=True, text=True, timeout=45)
        lines = [line for line in p.stdout.splitlines() if layer == "disk" or ACCEL2_ID in line]
        evidence[layer] = {"argv": argv, "exit": p.returncode, "lines": lines}
    return evidence


def accel2_uuid(layer, record):
    # A successful scratch build or an approval prompt is not an inspection
    # of the release collection. Never execute commands from the evidence.
    if not isinstance(record, dict) or record.get("argv") != UUID_COMMANDS[layer]:
        raise ValueError("missing or wrong evidence source")
    if type(record.get("exit")) is not int or record["exit"] != 0:
        raise ValueError("command did not succeed")
    lines = record.get("lines")
    if not isinstance(lines, list) or any(not isinstance(line, str) for line in lines):
        raise ValueError("invalid evidence lines")
    if layer == "disk":
        pattern = rf"UUID:\s+({UUID})\s+\(x86_64\)\s+{re.escape(ACCEL2_DISK)}"
        rows = [line for line in lines if "(x86_64)" in line]
    else:
        name = re.escape(ACCEL2_ID)
        rows = [line for line in lines if re.search(rf"(?<![\w.-]){name}(?![\w.-])", line)]
        if layer == "auxkc":
            pattern = rf"{name}:?\s+(?:UUID:\s*)?({UUID})"
        else:
            # showloaded may prefix the identifier with index, refs,
            # address, size and wired size, followed by dependency indexes.
            prefix = r"(?:\d+\s+\d+\s+(?:0x[\da-fA-F]+\s+){3})?"
            pattern = rf"{prefix}{name}\s+\([^)]+\)\s+({UUID})(?:\s+<[\d ]*>)?"
    if len(rows) != 1:
        raise ValueError(f"expected one Accel2 row, found {len(rows)}")
    match = re.fullmatch(pattern, rows[0].strip())
    if layer == "auxkc" and not match:
        # Tahoe prints bundle ID, version, installed path and (UUID).
        # Do not accept a similarly named kext in a staging directory.
        bundle = re.escape(str(Path(ACCEL2_DISK).parents[2]))
        match = re.fullmatch(rf"{name}\s+[0-9]+(?:\.[0-9]+){{2}}\s+{bundle}\s+\(({UUID})\)",
                             rows[0].strip())
    if not match or not int(match[1].replace("-", ""), 16):
        raise ValueError("missing or invalid Accel2 UUID")
    return match[1].upper()


def verify_accel2(evidence, expected=None):
    values, errors = {}, []
    if not isinstance(evidence, dict) or type(evidence.get("schema")) is not int or evidence["schema"] != 1:
        return values, ["invalid Accel2 evidence schema"]
    for layer in UUID_COMMANDS:
        try:
            values[layer] = accel2_uuid(layer, evidence.get(layer))
        except ValueError as exc:
            errors.append(f"{layer}: {exc}")
    for left, right in (("disk", "auxkc"), ("auxkc", "loaded"), ("disk", "loaded")):
        if left in values and right in values and values[left] != values[right]:
            errors.append(f"Accel2 UUID mismatch: {left} != {right}")
    if expected is not None:
        if not isinstance(expected, str) or not re.fullmatch(UUID, expected) or not int(expected.replace("-", ""), 16):
            errors.append("invalid candidate Accel2 UUID")
        else:
            for layer, value in values.items():
                if value != expected.upper():
                    errors.append(f"Accel2 UUID mismatch: {layer} != candidate")
    return values, errors


def find_private_keys(root: Path):
    hits = []
    for dirpath, _, filenames in os.walk(root):
        for name in filenames:
            if name.lower().endswith(PRIVATE_KEY_SUFFIXES):
                hits.append(str(Path(dirpath, name).relative_to(root)))
    return sorted(hits)


def run_cmd(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def verify_kext(path: Path, allow_no_rlc_autoload: bool = False, skip_codesign: bool = False):
    errors = []
    warnings = []
    if not path.is_dir():
        return [f"kext not found: {path}"], warnings

    info_path = path / "Contents" / "Info.plist"
    if not info_path.is_file():
        errors.append(f"missing Info.plist: {info_path}")
        return errors, warnings

    try:
        info = plistlib.loads(info_path.read_bytes())
    except Exception as exc:
        return [f"invalid Info.plist {info_path}: {exc}"], warnings

    bundle_id = info.get("CFBundleIdentifier")
    if bundle_id != "org.rednavi.Navi33P4":
        errors.append(f"unexpected CFBundleIdentifier {bundle_id!r} (expected 'org.rednavi.Navi33P4')")

    keys = find_private_keys(path)
    if keys:
        errors.append(f"private key material found inside kext: {', '.join(keys)}")

    binary_path = path / "Contents" / "MacOS" / "RedNaviNavi33P4"
    binary_data = None
    if not binary_path.is_file():
        errors.append(f"missing kext binary: {binary_path}")
    else:
        binary_data = binary_path.read_bytes()

    manifest_path = path / "Contents" / "Resources" / "firmware-inputs.json"
    if not manifest_path.is_file():
        errors.append(f"missing firmware manifest: {manifest_path}")
    else:
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception as exc:
            errors.append(f"invalid firmware-inputs.json: {exc}")
            manifest = None
        if isinstance(manifest, dict):
            if manifest.get("schema") != 1:
                errors.append(f"unexpected firmware manifest schema: {manifest.get('schema')!r}")
            asic = manifest.get("firmware_asic")
            if not isinstance(asic, str) or asic.strip().lower().replace(" ", "") != "navi33":
                errors.append(f"unexpected firmware_asic: {asic!r}")
            rlc_ok = manifest.get("rlc_autoload_compiled") is True
            if not rlc_ok and not allow_no_rlc_autoload:
                errors.append(
                    "rlc_autoload_compiled is not true; rebuild with "
                    "`make navi33-p4 NAVI33_RLC_AUTOLOAD_UNSAFE=1` for Metal desktop "
                    "(or pass --allow-no-rlc-autoload for non-Metal lab builds)"
                )
            elif not rlc_ok:
                warnings.append("rlc_autoload_compiled is false (allowed explicitly)")

    if binary_data is not None and not allow_no_rlc_autoload:
        if RLC_AUTOLOAD_BINARY_MARKER not in binary_data:
            errors.append(
                f"kext binary lacks {RLC_AUTOLOAD_BINARY_MARKER.decode()!r}; "
                "RN_ENABLE_NAVI33_RLC_AUTOLOAD_UNSAFE was not compiled into the binary"
            )

    if not skip_codesign:
        res = run_cmd(["codesign", "--verify", "--strict", str(path)])
        if res.returncode != 0:
            errors.append(f"codesign --verify failed for kext: {(res.stderr or res.stdout).strip()}")

    return errors, warnings


def verify_bundle(
    path: Path,
    require_anchor_ca: bool = False,
    skip_codesign: bool = False,
    skip_otool: bool = False,
):
    errors = []
    warnings = []
    if require_anchor_ca and skip_codesign:
        errors.append("cannot require AMFIAnchor while skipping codesign")
    if not path.is_dir():
        return [f"bundle not found: {path}"], warnings

    info_path = path / "Contents" / "Info.plist"
    if not info_path.is_file():
        return [f"missing Info.plist: {info_path}"], warnings

    try:
        info = plistlib.loads(info_path.read_bytes())
    except Exception as exc:
        return [f"invalid Info.plist {info_path}: {exc}"], warnings

    bundle_id = info.get("CFBundleIdentifier")
    if bundle_id != "org.rednavi.RedNaviMTLDriver":
        errors.append(f"unexpected CFBundleIdentifier {bundle_id!r} (expected 'org.rednavi.RedNaviMTLDriver')")

    keys = find_private_keys(path)
    if keys:
        errors.append(f"private key material found inside bundle: {', '.join(keys)}")

    exe = path / "Contents" / "MacOS" / "RedNaviMTLDriver"
    if not exe.is_file():
        errors.append(f"missing bundle executable: {exe}")

    vk_dir = path / "Contents" / "Resources" / "vk"
    mac = exe.parent
    external = mac / "librn_m2v.dylib"
    backend = info.get("RNMetalBackend")
    if backend not in (None, "rn-m2v"):
        errors.append(f"unknown Metal backend: {backend!r}")
    m2v = backend == "rn-m2v" or external.is_file()
    required = [vk_dir / "libvulkan_radeon.dylib"]
    native = vk_dir.parent / "RedNaviVCNEncoder.bundle"
    native_binary = native / "Contents/MacOS/RedNaviVCNEncoder"
    if "RNVideoEncoders" in info:
        if not m2v or info["RNVideoEncoders"] is not True or info.get("RNVideoDecoder") is not True:
            errors.append("invalid native encoder configuration")
        metadata = native / "Contents/Info.plist"
        required += [native_binary, metadata]
        try:
            codec_info = plistlib.loads(metadata.read_bytes())
            codecs = codec_info.get("CMClassImplementations", [])
            pairs = {(row.get("CMClassImplementationID"), row.get("CMMatchingInfo", {}).get("VTCodecType"))
                     for row in codecs if row.get("CMFactoryFunction") == "RedNaviVCNEncoderCreate"
                     and row.get("CMClassID") == "com.apple.videotoolbox.videoencoder"
                     and row.get("CMMatchingInfo", {}).get("VTIsHardwareAccelerated") is True}
            if (native.is_symlink() or (native / "Contents").is_symlink()
                    or (native / "Contents/MacOS").is_symlink()
                    or codec_info.get("CFBundleIdentifier") != "org.rednavi.RedNaviVCNEncoder"
                    or codec_info.get("CFBundleExecutable") != native_binary.name
                    or len(codecs) != 2 or pairs != {("org.rednavi.vcn.h264", "avc1"), ("org.rednavi.vcn.hevc", "hvc1")}):
                errors.append("unexpected native encoder metadata")
        except (OSError, ValueError, TypeError, AttributeError, plistlib.InvalidFileException) as exc:
            errors.append(f"unreadable native encoder metadata: {exc}")
    elif native.exists() or native.is_symlink():
        errors.append("native encoder present without RNVideoEncoders")
    translator = vk_dir / "librn_air2spirv.dylib"
    air_manifest = vk_dir / "air-manifest.txt"
    if m2v:
        if translator.exists() or air_manifest.exists():
            errors.append("mixed AIR and rn-m2v runtimes")
        if backend is None and info.get("CFBundleVersion") == "0.0.49":
            warnings.append("pre-manifest rn-m2v build, revision unavailable")
        elif not backend or not re.fullmatch("[0-9a-f]{40}", str(info.get("RNMetal2VulkanRevision", ""))):
            errors.append("missing or invalid rn-m2v backend or upstream revision")
        required += [external, vk_dir / "libvulkan.1.dylib"]
        decoder = mac / "librn_vcn.dylib"
        encoder = mac / "librn_venc.dylib"
        if "RNStarDeskEncoderUID" in info:
            uid = info["RNStarDeskEncoderUID"]
            if type(uid) is not int or uid < 501 or info.get("RNVideoDecoder") is not True:
                errors.append("invalid StarDesk encoder admission")
            required.append(encoder)
        elif encoder.exists() or encoder.is_symlink():
            errors.append("StarDesk encoder without signed user admission")
        transport = mac / "librn_targets.dylib"
        if info.get("RNMetalDCNTargets", False) is not transport.is_file():
            errors.append("rn-m2v display transport does not match the bundle")
        if info.get("RNMetalDCNTargets"):
            required.append(transport)
        if backend == "rn-m2v":
            if info.get("CFBundleExecutable") != exe.name:
                errors.append("unexpected rn-m2v executable name")
            if info.get("RNVideoDecoder") is not decoder.is_file():
                errors.append("rn-m2v decoder manifest does not match the bundle")
            source_hash = info.get("RNMetalSourceSHA256")
            sources = path.parent / "source-manifest.json"
            if not re.fullmatch("[0-9a-f]{64}", str(source_hash)):
                errors.append("missing or invalid rn-m2v source digest")
            elif sources.is_file() and hashlib.sha256(sources.read_bytes()).hexdigest() != source_hash:
                errors.append("rn-m2v source manifest SHA256 mismatch")
            runtime_hash = info.get("RNMetalRuntimeSHA256")
            # Older bundles predate the RADV manifest. Check the packaged ICD
            # independently of the external Metal runtime when present.
            if "RNMetalRADVSHA256" in info or "RNMetalRADVUUID" in info:
                radv = vk_dir / "libvulkan_radeon.dylib"
                if radv.is_file() and not radv.is_symlink():
                    if info.get("RNMetalRADVSHA256") != hashlib.sha256(radv.read_bytes()).hexdigest():
                        errors.append("rn-m2v RADV SHA256 mismatch")
            if external.is_file() and not external.is_symlink():
                if runtime_hash != hashlib.sha256(external.read_bytes()).hexdigest():
                    errors.append("rn-m2v runtime SHA256 mismatch")
            if type(info.get("RNMetalRuntimeExports")) is not int or info["RNMetalRuntimeExports"] < 1:
                errors.append("missing rn-m2v export count")
        if info.get("RNVideoDecoder") or decoder.is_file():
            required += [decoder, vk_dir / "libavcodec.62.dylib", vk_dir / "libavutil.60.dylib"]
    else:
        required += [translator, air_manifest]
    for required_file in required:
        if not required_file.is_file() or required_file.is_symlink() or not required_file.stat().st_size:
            errors.append(f"missing or invalid bundle dependency: {required_file}")

    dylibs = sorted(vk_dir.glob("*.dylib")) + sorted(mac.glob("*.dylib"))
    if not skip_otool:
        if m2v and external.is_file() and exe.is_file():
            imports = run_cmd(["nm", "-guj", str(exe)])
            exports = run_cmd(["nm", "-gjU", str(external)])
            needed = {s for s in imports.stdout.splitlines() if s.startswith("_rn_m2v_")}
            provided = {s for s in exports.stdout.splitlines() if s.startswith("_rn_m2v_")}
            if imports.returncode or exports.returncode or not needed or not needed <= provided:
                errors.append(f"rn-m2v entry points missing or unreadable: {sorted(needed - provided)}")
            if backend and len(provided) != info.get("RNMetalRuntimeExports"):
                errors.append("rn-m2v export count mismatch")
        for dylib in [exe] + dylibs + ([native_binary] if native.is_dir() else []):
            res = run_cmd(["otool", "-L", str(dylib)])
            if res.returncode != 0:
                errors.append(f"otool -L failed for {dylib.name}: {(res.stderr or res.stdout).strip()}")
                continue
            if m2v and dylib == exe and not any(
                line.strip().startswith("@loader_path/librn_m2v.dylib ")
                for line in res.stdout.splitlines()[1:]
            ):
                errors.append("Metal executable does not link the bundled rn-m2v runtime")
            if m2v and dylib == exe and bool(info.get("RNMetalDCNTargets")) != any(
                line.strip().startswith("@loader_path/librn_targets.dylib ")
                for line in res.stdout.splitlines()[1:]
            ):
                errors.append("Metal executable display transport link does not match its manifest")
            for line in res.stdout.splitlines()[1:]:
                if "/opt/local/" in line or "/Users/" in line:
                    errors.append(f"{dylib.name} links external path: {line.strip()}")

    if not skip_codesign:
        res = run_cmd(["codesign", "--verify", "--deep", "--strict", str(path)])
        if res.returncode != 0:
            errors.append(f"codesign --verify --deep --strict failed: {(res.stderr or res.stdout).strip()}")
        if native.is_dir() and run_cmd(["codesign", "--verify", "--strict", str(native)]).returncode:
            errors.append("invalid native encoder signature")
        if require_anchor_ca:
            targets = [path] + dylibs + ([native] if native.is_dir() else [])
            for target in targets:
                res = run_cmd(["codesign", "-dvvv", str(target)])
                combined = (res.stdout or "") + "\n" + (res.stderr or "")
                chain = [l for l in combined.splitlines() if l.startswith("Authority=")]
                expected = ["Authority=RedNavi Local Software Signing",
                            "Authority=RedNavi Local Code Signing CA", ROOT_CA_AUTHORITY]
                if res.returncode != 0 or chain != expected:
                    errors.append(f"{target.name} missing full AMFIAnchor chain ({ROOT_CA_AUTHORITY})")

    return errors, warnings


def verify_config_plist(path: Path, expect_p4: bool = True):
    errors = []
    warnings = []
    if not path.is_file():
        return [f"config.plist not found: {path}"], warnings

    try:
        cfg = plistlib.loads(path.read_bytes())
    except Exception as exc:
        return [f"invalid config.plist {path}: {exc}"], warnings

    boot_args = (
        cfg.get("NVRAM", {})
        .get("Add", {})
        .get(NVRAM_BOOT_GUID, {})
        .get("boot-args", "")
    )
    if not isinstance(boot_args, str):
        errors.append("NVRAM boot-args is not a string")
        tokens = []
    else:
        tokens = boot_args.split()

    token_map = {}
    for tok in tokens:
        if "=" in tok:
            k, v = tok.split("=", 1)
            token_map[k] = v
        else:
            token_map[tok] = ""

    kext_entries = cfg.get("Kernel", {}).get("Add", [])
    kext_by_path = {}
    if isinstance(kext_entries, list):
        for entry in kext_entries:
            if isinstance(entry, dict) and isinstance(entry.get("BundlePath"), str):
                kext_by_path[os.path.basename(entry["BundlePath"])] = entry

    if expect_p4:
        if "rednavi_ladder33" in token_map:
            errors.append(
                "boot-args contains legacy rednavi_ladder33="
                f"{token_map['rednavi_ladder33']}; conflicts with Navi33P4 desktop stack"
            )
        if token_map.get("rednavi_navi33_unsafe_p4") != "1":
            errors.append("boot-args missing rednavi_navi33_unsafe_p4=1")
        p4_entry = kext_by_path.get("RedNaviNavi33P4.kext")
        if p4_entry is not None and p4_entry.get("Enabled") is not True:
            errors.append("Kernel/Add entry RedNaviNavi33P4.kext is not Enabled=true")
        legacy_entry = kext_by_path.get("RedNavi.kext")
        if legacy_entry is not None and legacy_entry.get("Enabled") is True:
            errors.append("Kernel/Add entry RedNavi.kext is Enabled=true (must be disabled with P4)")
        anchor_entry = kext_by_path.get("AMFIAnchor.kext")
        if anchor_entry is not None and anchor_entry.get("Enabled") is not True:
            errors.append("Kernel/Add entry AMFIAnchor.kext is not Enabled=true")

    if token_map.get("rednavi_accel2_force_ready") == "1" and token_map.get("rednavi_mtl_gate") == "2":
        warnings.append(
            "rednavi_accel2_force_ready=1 with rednavi_mtl_gate=2: persistent CoreDisplay useMetal=1 "
            "has no automatic CPU fallback if MetalDevice creation returns nil (keep recovery EFI "
            "and SSH /Users/Shared/rednavi-off ready)"
        )

    return errors, warnings


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture-accel2", action="store_true",
                        help="print disk, official release AuxKC and loaded evidence on macOS")
    parser.add_argument("--accel2-evidence", type=Path, help="verify saved Accel2 UUID evidence offline")
    parser.add_argument("--expected-accel2-uuid", help="also require the x86_64 UUID of the intended candidate")
    parser.add_argument("--kext", type=Path, help="Path to RedNaviNavi33P4.kext")
    parser.add_argument("--bundle", type=Path, help="Path to RedNaviMTLDriver.bundle")
    parser.add_argument("--config-plist", type=Path, help="Path to OpenCore config.plist")
    parser.add_argument("--allow-no-rlc-autoload", action="store_true")
    parser.add_argument("--require-anchor-ca", action="store_true")
    parser.add_argument("--skip-codesign", action="store_true")
    parser.add_argument("--skip-otool", action="store_true")
    args = parser.parse_args(argv)

    if args.expected_accel2_uuid is not None and not args.accel2_evidence:
        parser.error("--expected-accel2-uuid requires --accel2-evidence")
    if args.capture_accel2:
        if any(value for key, value in vars(args).items() if key != "capture_accel2"):
            parser.error("--capture-accel2 is a standalone read-only operation")
        try:
            evidence = capture_accel2()
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            print(f"FAIL: {exc}", file=sys.stderr)
            return 1
        print(json.dumps(evidence, indent=2))
        return int(any(evidence[layer]["exit"] for layer in UUID_COMMANDS))
    if not any((args.kext, args.bundle, args.config_plist, args.accel2_evidence)):
        parser.error("supply --kext, --bundle, --config-plist or --accel2-evidence")

    all_errors = []
    all_warnings = []

    if args.accel2_evidence:
        try:
            evidence = json.loads(args.accel2_evidence.read_text(encoding="utf-8"))
            values, errors = verify_accel2(evidence, args.expected_accel2_uuid)
        except (OSError, ValueError) as exc:
            values, errors = {}, [f"cannot read evidence: {exc}"]
        for layer in UUID_COMMANDS:
            print(f"Accel2 {layer} UUID {values.get(layer, 'unknown')}")
        all_errors.extend(f"[accel2] {e}" for e in errors)

    if args.kext:
        errs, warns = verify_kext(
            args.kext,
            allow_no_rlc_autoload=args.allow_no_rlc_autoload,
            skip_codesign=args.skip_codesign,
        )
        all_errors.extend(f"[kext] {e}" for e in errs)
        all_warnings.extend(f"[kext] {w}" for w in warns)

    if args.bundle:
        errs, warns = verify_bundle(
            args.bundle,
            require_anchor_ca=args.require_anchor_ca,
            skip_codesign=args.skip_codesign,
            skip_otool=args.skip_otool,
        )
        all_errors.extend(f"[bundle] {e}" for e in errs)
        all_warnings.extend(f"[bundle] {w}" for w in warns)

    if args.config_plist:
        errs, warns = verify_config_plist(args.config_plist)
        all_errors.extend(f"[config] {e}" for e in errs)
        all_warnings.extend(f"[config] {w}" for w in warns)

    for w in all_warnings:
        print(f"WARN: {w}", file=sys.stderr)
    for e in all_errors:
        print(f"FAIL: {e}", file=sys.stderr)
    if all_errors:
        return 1
    if args.accel2_evidence and not any((args.kext, args.bundle, args.config_plist)):
        print("PASS: saved Accel2 UUIDs agree (disk, release AuxKC, loaded).")
    else:
        print("PASS: Navi 33 deployment checks succeeded.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
