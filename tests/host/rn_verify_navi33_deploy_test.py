# SPDX-License-Identifier: BSD-3-Clause
"""Unit tests for tools/rn_verify_navi33_deploy.py."""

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
