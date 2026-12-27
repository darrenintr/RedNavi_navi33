# SPDX-License-Identifier: BSD-3-Clause
"""Unit tests for tools/rn_verify_navi33_deploy.py."""

import hashlib
import json
from pathlib import Path
import plistlib
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import rn_verify_navi33_deploy as verifier  # noqa: E402


def make_kext(base: Path, rlc_ok: bool = True, marker: bool = True, asic: str = "navi33") -> Path:
    kext = base / "RedNaviNavi33P4.kext"
    (kext / "Contents" / "MacOS").mkdir(parents=True)
    (kext / "Contents" / "Resources").mkdir(parents=True)
    (kext / "Contents" / "Info.plist").write_bytes(
        plistlib.dumps({"CFBundleIdentifier": "org.rednavi.Navi33P4"})
    )
    payload = b"prefix RedNavi: native SMU setup suffix" if marker else b"no-rlc-marker"
    (kext / "Contents" / "MacOS" / "RedNaviNavi33P4").write_bytes(payload)
    manifest = {
        "schema": 1,
        "firmware_asic": asic,
        "rlc_autoload_compiled": rlc_ok,
        "smu_mailbox_compiled": False,
        "headers": {},
    }
    (kext / "Contents" / "Resources" / "firmware-inputs.json").write_text(
        json.dumps(manifest), encoding="utf-8"
    )
    return kext


def make_bundle(base: Path, include_air: bool = True, include_manifest: bool = True) -> Path:
    bundle = base / "RedNaviMTLDriver.bundle"
    (bundle / "Contents" / "MacOS").mkdir(parents=True)
    (bundle / "Contents" / "Resources" / "vk").mkdir(parents=True)
    (bundle / "Contents" / "Info.plist").write_bytes(
        plistlib.dumps({"CFBundleIdentifier": "org.rednavi.RedNaviMTLDriver"})
    )
    (bundle / "Contents" / "MacOS" / "RedNaviMTLDriver").write_bytes(b"exe")
    (bundle / "Contents" / "Resources" / "vk" / "libvulkan_radeon.dylib").write_bytes(b"vk")
    if include_air:
        (bundle / "Contents" / "Resources" / "vk" / "librn_air2spirv.dylib").write_bytes(b"air")
    if include_manifest:
        (bundle / "Contents" / "Resources" / "vk" / "air-manifest.txt").write_text("ok\n", encoding="utf-8")
    return bundle


def make_config(base: Path, boot_args: str, kexts=None) -> Path:
    if kexts is None:
        kexts = [
            {"BundlePath": "AMFIAnchor.kext", "Enabled": True},
            {"BundlePath": "RedNaviNavi33P4.kext", "Enabled": True},
            {"BundlePath": "RedNavi.kext", "Enabled": False},
        ]
    cfg = {
        "NVRAM": {"Add": {verifier.NVRAM_BOOT_GUID: {"boot-args": boot_args}}},
        "Kernel": {"Add": kexts},
    }
    path = base / "config.plist"
    path.write_bytes(plistlib.dumps(cfg))
    return path


class VerifyNavi33DeployTest(unittest.TestCase):
    def test_valid_navi33_title_case_asic(self):
        with tempfile.TemporaryDirectory() as td:
            kext = make_kext(Path(td), asic="Navi 33")
            errs, warns = verifier.verify_kext(kext, skip_codesign=True)
            self.assertEqual(errs, [])
            self.assertEqual(warns, [])

    def test_valid_kext_passes(self):
        with tempfile.TemporaryDirectory() as td:
            kext = make_kext(Path(td))
            errs, warns = verifier.verify_kext(kext, skip_codesign=True)
            self.assertEqual(errs, [])
            self.assertEqual(warns, [])

    def test_kext_without_rlc_autoload_fails_closed(self):
        with tempfile.TemporaryDirectory() as td:
            kext = make_kext(Path(td), rlc_ok=False, marker=False)
            errs, _ = verifier.verify_kext(kext, skip_codesign=True)
            self.assertTrue(any("rlc_autoload_compiled" in e for e in errs))
            self.assertTrue(any("native SMU setup" in e for e in errs))
            errs_ok, warns = verifier.verify_kext(
                kext, allow_no_rlc_autoload=True, skip_codesign=True
            )
            self.assertEqual(errs_ok, [])
            self.assertTrue(warns)

    def test_kext_stale_manifest_without_binary_marker_fails(self):
        with tempfile.TemporaryDirectory() as td:
            kext = make_kext(Path(td), rlc_ok=True, marker=False)
            errs, _ = verifier.verify_kext(kext, skip_codesign=True)
            self.assertTrue(any("native SMU setup" in e for e in errs))

    def test_kext_private_key_and_wrong_asic_fail(self):
        with tempfile.TemporaryDirectory() as td:
            kext = make_kext(Path(td), asic="navi32")
            (kext / "Contents" / "Resources" / "ca.key").write_text("secret", encoding="utf-8")
            errs, _ = verifier.verify_kext(kext, skip_codesign=True)
            self.assertTrue(any("private key" in e for e in errs))
            self.assertTrue(any("firmware_asic" in e for e in errs))

    def test_bundle_checks(self):
        with tempfile.TemporaryDirectory() as td:
            good = make_bundle(Path(td))
            errs, _ = verifier.verify_bundle(good, skip_codesign=True, skip_otool=True)
            self.assertEqual(errs, [])

            bad = make_bundle(Path(td) / "bad", include_air=False, include_manifest=False)
            (bad / "Contents" / "Resources" / "signing.pem").write_text("x", encoding="utf-8")
            errs, _ = verifier.verify_bundle(bad, skip_codesign=True, skip_otool=True)
            self.assertTrue(any("librn_air2spirv.dylib" in e for e in errs))
            self.assertTrue(any("air-manifest.txt" in e for e in errs))
            self.assertTrue(any("private key" in e for e in errs))

    def test_external_metal_dependencies(self):
        with tempfile.TemporaryDirectory() as td:
            bundle = make_bundle(Path(td), False, False)
            contents = bundle / "Contents"
            plist = contents / "Info.plist"
            vk = contents / "Resources/vk"
            mac = contents / "MacOS"
            info = plistlib.loads(plist.read_bytes())
            info.update(RNMetalBackend="rn-m2v", RNMetal2VulkanRevision="b" * 40, RNVideoDecoder=True,
                        CFBundleExecutable="RedNaviMTLDriver", RNMetalRuntimeExports=1,
                        RNMetalSourceSHA256=hashlib.sha256(b"{}").hexdigest(),
                        RNMetalRuntimeSHA256=hashlib.sha256(b"library").hexdigest())
            plist.write_bytes(plistlib.dumps(info))
            def errors():
                return verifier.verify_bundle(bundle, skip_codesign=True, skip_otool=True)[0]
            files = [mac / "librn_m2v.dylib", mac / "librn_vcn.dylib", vk / "libvulkan.1.dylib",
                     vk / "libavcodec.62.dylib", vk / "libavutil.60.dylib"]
            for dep in files:
                self.assertTrue(any(dep.name in e for e in errors()))
                dep.write_bytes(b"library")
            self.assertEqual(errors(), [])
            sources = bundle.parent / "source-manifest.json"
            sources.write_bytes(b"changed")
            self.assertTrue(any("source manifest SHA256" in e for e in errors()))
            sources.write_bytes(b"{}")
            self.assertEqual(errors(), [])
            transport = mac / "librn_targets.dylib"
            transport.write_bytes(b"transport")
            self.assertTrue(any("display transport" in e for e in errors()))
            info["RNMetalDCNTargets"] = True
            plist.write_bytes(plistlib.dumps(info))
            self.assertEqual(errors(), [])
            transport.unlink()
            self.assertTrue(any("display transport" in e for e in errors()))
            del info["RNMetalDCNTargets"]
            plist.write_bytes(plistlib.dumps(info))
            files[0].write_bytes(b"wrong runtime")
            self.assertTrue(any("SHA256" in e for e in errors()))
            files[0].write_bytes(b"library")
            info["RNVideoDecoder"] = False
            plist.write_bytes(plistlib.dumps(info))
            self.assertTrue(any("decoder manifest" in e for e in errors()))
            (vk / "librn_air2spirv.dylib").write_bytes(b"old")
            self.assertTrue(any("mixed" in e for e in errors()))
            info["RNMetal2VulkanRevision"] = "invalid"
            plist.write_bytes(plistlib.dumps(info))
            self.assertTrue(any("revision" in e for e in errors()))

    def test_pre_manifest_external_bundle(self):
        with tempfile.TemporaryDirectory() as td:
            bundle = make_bundle(Path(td), False, False)
            contents = bundle / "Contents"
            (contents / "MacOS/librn_m2v.dylib").write_bytes(b"runtime")
            (contents / "Resources/vk/libvulkan.1.dylib").write_bytes(b"loader")
            plist = contents / "Info.plist"
            info = plistlib.loads(plist.read_bytes())
            info["CFBundleVersion"] = "0.0.49"
            plist.write_bytes(plistlib.dumps(info))
            errs, warns = verifier.verify_bundle(bundle, skip_codesign=True, skip_otool=True)
            self.assertEqual(errs, [])
            self.assertTrue(any("pre-manifest" in w for w in warns))
            info["CFBundleVersion"] = "0.0.50"
            plist.write_bytes(plistlib.dumps(info))
            errs, _ = verifier.verify_bundle(bundle, skip_codesign=True, skip_otool=True)
            self.assertTrue(any("revision" in e for e in errs))

    def test_anchor_check_cannot_be_skipped(self):
        with tempfile.TemporaryDirectory() as td:
            errs, _ = verifier.verify_bundle(make_bundle(Path(td)), require_anchor_ca=True,
                                             skip_codesign=True, skip_otool=True)
            self.assertTrue(any("AMFIAnchor" in e for e in errs))

    def test_config_plist_checks(self):
        with tempfile.TemporaryDirectory() as td:
            good = make_config(
                Path(td),
                "rednavi_navi33_unsafe_p4=1 rednavi_accel2_force_ready=1 rednavi_mtl_gate=2",
            )
            errs, warns = verifier.verify_config_plist(good)
            self.assertEqual(errs, [])
            self.assertTrue(any("useMetal=1" in w for w in warns))

            bad = make_config(
                Path(td),
                "rednavi_ladder33=4",
                kexts=[
                    {"BundlePath": "AMFIAnchor.kext", "Enabled": False},
                    {"BundlePath": "RedNaviNavi33P4.kext", "Enabled": False},
                    {"BundlePath": "RedNavi.kext", "Enabled": True},
                ],
            )
            errs, _ = verifier.verify_config_plist(bad)
            self.assertTrue(any("rednavi_ladder33=4" in e for e in errs))
            self.assertTrue(any("rednavi_navi33_unsafe_p4=1" in e for e in errs))
            self.assertTrue(any("RedNaviNavi33P4.kext" in e for e in errs))
            self.assertTrue(any("RedNavi.kext" in e for e in errs))
            self.assertTrue(any("AMFIAnchor.kext" in e for e in errs))


if __name__ == "__main__":
    unittest.main()
