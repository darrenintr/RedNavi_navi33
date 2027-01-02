# SPDX-License-Identifier: BSD-3-Clause
"""Unit tests for tools/rn_verify_navi33_deploy.py."""

import hashlib
import contextlib
import io
import json
from pathlib import Path
import plistlib
import sys
import tempfile
import unittest
from unittest import mock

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
            radv = vk / "libvulkan_radeon.dylib"
            original = radv.read_bytes()
            info["RNMetalRADVSHA256"] = hashlib.sha256(original).hexdigest()
            plist.write_bytes(plistlib.dumps(info))
            self.assertEqual(errors(), [])
            radv.write_bytes(b"other ICD")
            self.assertTrue(any("RADV SHA256 mismatch" in e for e in errors()))
            radv.write_bytes(original)
            self.assertEqual(errors(), [])
            stream = mac / "librn_venc.dylib"
            stream.write_bytes(b"encoder")
            self.assertTrue(any("without signed user" in e for e in errors()))
            for uid in (True, 0, 500, "501"):
                info["RNStarDeskEncoderUID"] = uid
                plist.write_bytes(plistlib.dumps(info))
                self.assertTrue(any("encoder admission" in e for e in errors()))
            info["RNStarDeskEncoderUID"] = 501
            plist.write_bytes(plistlib.dumps(info))
            self.assertEqual(errors(), [])
            stream.unlink()
            self.assertTrue(any("librn_venc.dylib" in e for e in errors()))
            del info["RNStarDeskEncoderUID"]
            native = contents / "Resources/RedNaviVCNEncoder.bundle/Contents"
            (native / "MacOS").mkdir(parents=True)
            metadata = native / "Info.plist"
            metadata.write_bytes((Path(__file__).resolve().parents[2] / "RedNaviVideo/Encoder-Info.plist").read_bytes())
            plist.write_bytes(plistlib.dumps(info))
            self.assertTrue(any("without RNVideoEncoders" in e for e in errors()))
            info["RNVideoEncoders"] = True
            plist.write_bytes(plistlib.dumps(info))
            self.assertTrue(any("MacOS/RedNaviVCNEncoder" in e for e in errors()))
            (native / "MacOS/RedNaviVCNEncoder").write_bytes(b"native")
            self.assertEqual(errors(), [])
            valid = metadata.read_bytes()
            metadata.write_bytes(valid.replace(b"org.rednavi.vcn.hevc", b"org.rednavi.vcn.bad"))
            self.assertTrue(any("native encoder metadata" in e for e in errors()))
            metadata.write_bytes(valid)
            info["RNVideoEncoders"] = 1
            plist.write_bytes(plistlib.dumps(info))
            self.assertTrue(any("invalid native encoder" in e for e in errors()))
            info["RNVideoEncoders"] = True
            plist.write_bytes(plistlib.dumps(info))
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


class Accel2UUIDTest(unittest.TestCase):
    new = "ABCD1234-5678-90AB-CDEF-0123456789AB"
    old = "AA000000-1111-2222-3333-444444444444"

    def evidence(self, auxkc=None, loaded=None):
        lines = {
            "disk": [f"UUID: {self.new.lower()} (x86_64) {verifier.ACCEL2_DISK}",
                     f"UUID: {self.old} (arm64) {verifier.ACCEL2_DISK}"],
            "auxkc": [f"org.rednavi.RedNaviFB {self.old}", f"{verifier.ACCEL2_ID}\t{auxkc or self.new}"],
            "loaded": [f"  140  0 0xffffff7f97174000 0x8000 0x8000 {verifier.ACCEL2_ID} "
                       f"(0.0.22) {loaded or self.new} <139 131 130 90 18 7 6 3 1>"],
        }
        return {"schema": 1, **{k: {"argv": list(v), "exit": 0, "lines": lines[k]}
                                for k, v in verifier.UUID_COMMANDS.items()}}

    def test_capture_uses_the_official_collection(self):
        data = self.evidence()
        def fake(argv, **kwargs):
            layer = next(k for k, v in verifier.UUID_COMMANDS.items() if v == argv)
            return mock.Mock(returncode=0, stdout="\n".join(data[layer]["lines"]))
        with mock.patch.object(sys, "platform", "darwin"), mock.patch.object(
                verifier.subprocess, "run", side_effect=fake) as calls:
            captured = verifier.capture_accel2()
        self.assertEqual(calls.call_count, 3)
        self.assertEqual(captured["auxkc"]["argv"][1:], [
            "inspect", "-V", "release", "--no-variant-extension", "-A",
            "/Library/KernelCollections/AuxiliaryKernelExtensions.kc", "--show-kext-uuids"])
        self.assertEqual(verifier.verify_accel2(captured), (dict.fromkeys(verifier.UUID_COMMANDS, self.new), []))

    def test_kmutil_release_table_with_extension_path(self):
        data = self.evidence()
        row = (f"{verifier.ACCEL2_ID}\t0.0.23\t/Library/Extensions/"
               f"RedNaviAccel2.kext\t({self.new.lower()})")
        data["auxkc"]["lines"] = [row]
        values, errors = verifier.verify_accel2(data, self.new)
        self.assertEqual(errors, [])
        self.assertEqual(values["auxkc"], self.new)
        for bad in (row.replace("/Library", "/tmp/Library"), row[:-1],
                    row + " extra", row.replace("0.0.23", "staged")):
            data["auxkc"]["lines"] = [bad]
            values, errors = verifier.verify_accel2(data)
            self.assertNotIn("auxkc", values)
            self.assertTrue(errors)

    def test_mixed_versions_and_same_version_rebuild(self):
        mixed = self.evidence(self.old, self.old)
        mixed["loaded"]["lines"][0] = mixed["loaded"]["lines"][0].replace("0.0.22", "0.0.21")
        values, errors = verifier.verify_accel2(mixed)
        self.assertEqual(values, {"disk": self.new, "auxkc": self.old, "loaded": self.old})
        self.assertEqual(len(errors), 2)
        for layer in ("auxkc", "loaded"):
            _, errors = verifier.verify_accel2(self.evidence(**{layer: self.old}))
            self.assertTrue(any(f"disk != {layer}" in e for e in errors))
            self.assertTrue(any("auxkc != loaded" in e for e in errors))

    def test_reject_staged_or_unproven_inputs(self):
        for path in ("/tmp/probe.kc", verifier.AUXKC + ".new", "/Library/StagedExtensions/test.kc"):
            data = self.evidence()
            data["auxkc"]["argv"][-2] = path
            self.assertTrue(verifier.verify_accel2(data)[1])
        for layer in verifier.UUID_COMMANDS:
            with self.subTest(layer=layer):
                for bad in ({"lines": []}, {"lines": ["Approval required"]}, {"exit": 1},
                            {"lines": [f"{verifier.ACCEL2_ID}Extra {self.new}"]},
                            {"lines": self.evidence()[layer]["lines"] * 2}):
                    data = self.evidence()
                    data[layer].update(bad)
                    values, errors = verifier.verify_accel2(data)
                    self.assertTrue(errors)
                    self.assertNotIn(layer, values)
        for bad_uuid in ("not-a-uuid", self.new + "f", "00000000-0000-0000-0000-000000000000"):
            self.assertTrue(verifier.verify_accel2(self.evidence(bad_uuid))[1])

    def test_replay_cli_never_executes_evidence(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(verifier.subprocess, "run") as run:
            path = Path(td, "accel2.json")
            for evidence, rc in ((self.evidence(),0), (self.evidence(self.old,self.old),1), ({},1)):
                path.write_text(json.dumps(evidence), encoding="utf-8")
                out = io.StringIO()
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(verifier.main(["--accel2-evidence", str(path)]), rc)
                for layer in verifier.UUID_COMMANDS:
                    self.assertIn(f"Accel2 {layer} UUID", out.getvalue())
            run.assert_not_called()

    def test_three_matching_stale_images_do_not_match_candidate(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(verifier.subprocess, "run") as run:
            path = Path(td, "accel2.json")
            path.write_text(json.dumps(self.evidence()), encoding="utf-8")
            for expected, rc in ((self.new.lower(), 0), (self.old, 1), ("", 1),
                                 (self.new + "0", 1), ("00000000-0000-0000-0000-000000000000", 1)):
                with self.subTest(expected=expected):
                    errors = io.StringIO()
                    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(errors):
                        self.assertEqual(verifier.main(["--accel2-evidence", str(path),
                                                        "--expected-accel2-uuid", expected]), rc)
                    if expected == self.old:
                        for layer in verifier.UUID_COMMANDS:
                            self.assertIn(f"{layer} != candidate", errors.getvalue())
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
