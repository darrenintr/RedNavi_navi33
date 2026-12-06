# SPDX-License-Identifier: BSD-3-Clause
"""Verify firmware provenance and the probe build's optional input dependency."""

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/rn_kext_firmware_manifest.py"
sys.path.insert(0, str(ROOT / "tools"))
from firmware_allowlist import GC_DECLARED_DIGESTS, VCN_DECLARED_DIGESTS  # noqa: E402


class FirmwareManifestTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)

    def test_declared_digests_and_exact_header_identity(self):
        header = self.work / "psp_fw.h"
        data = (f'#define kRNExampleSourceBlob "{"A" * 40}"\n'
                f'static const char kRNPspSourceSha256[] =\n    "{"b" * 64}";\n'
                'static const char payload[] = "local bytes";\n').encode()
        header.write_bytes(data)
        result = self.work / "result.json"
        command = [sys.executable, str(TOOL), "--output", str(result), "--asic", "Navi 33",
                   "--enabled", "RN_HAVE_PSP_FW", f"RN_HAVE_PSP_FW={header}",
                   f"RN_HAVE_DMUB_FW={self.work / 'dmub_fw.h'}"]
        subprocess.run(command, check=True)
        record = json.loads(result.read_text())
        self.assertEqual(record["firmware_asic"], "Navi 33")
        self.assertEqual(record["headers"]["RN_HAVE_PSP_FW"], {
            "header": "psp_fw.h", "included": True, "header_sha256": hashlib.sha256(data).hexdigest(),
            "declared_source_digests": {"kRNExampleSourceBlob": "a" * 40, "kRNPspSourceSha256": "b" * 64},
        })
        self.assertEqual(record["headers"]["RN_HAVE_DMUB_FW"], {"header": "dmub_fw.h", "included": False})
        serialized = result.read_text()
        self.assertNotIn(str(self.work), serialized)
        self.assertNotIn("local bytes", serialized)

        header.write_bytes(data + b"// modified\n")
        failed = subprocess.run(command + ["--verify"], capture_output=True, text=True)
        self.assertEqual(failed.returncode, 1)
        self.assertIn("changed during the build", failed.stderr)
        self.assertEqual(result.read_text(), serialized)
        header.unlink()
        failed = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(failed.returncode, 1)
        self.assertIn("availability changed", failed.stderr)
        self.assertEqual(result.read_text(), serialized)

    def test_pinned_gc_and_psp_only_dmub_policies(self):
        gc_header = self.work / "gc_fw.h"
        dmub_header = self.work / "dmub_fw.h"
        gc_header.write_text(
            "#define RN_GC_FW_SOURCE_VERIFIED 1\n" +
            "".join(
                f'#define {name} "{digest}"\n'
                for name, digest in GC_DECLARED_DIGESTS.items()
            )
        )

        # Synthetic DMCUB header and metadata only, with an empty instruction region.
        dmub_input = self.work / "dcn_fixture.bin"
        data = bytearray(64 + 256 + 64 + 256)
        struct.pack_into("<I", data, 24, 64)
        struct.pack_into("<II", data, 32, len(data) - 64, 0)
        struct.pack_into("<I", data, 64 + 256, 0x444D5542)
        dmub_input.write_bytes(data)
        subprocess.run([sys.executable, str(ROOT / "tools/gen_dmub_fw_header.py"), str(dmub_input), "0", str(dmub_header)],
                       check=True, stdout=subprocess.DEVNULL)

        result = self.work / "generated.json"
        subprocess.run([sys.executable, str(TOOL), "--output", str(result), "--asic", "Navi 32",
                        "--enabled", "RN_HAVE_GC_FW RN_HAVE_DMUB_FW", f"RN_HAVE_GC_FW={gc_header}",
                        f"RN_HAVE_DMUB_FW={dmub_header}"], check=True)
        headers = json.loads(result.read_text())["headers"]
        self.assertEqual(headers["RN_HAVE_GC_FW"]["declared_source_digests"], GC_DECLARED_DIGESTS)
        self.assertEqual(headers["RN_HAVE_GC_FW"]["enforced_policy"], "RN_GC_FW_SOURCE_VERIFIED")
        self.assertEqual(headers["RN_HAVE_DMUB_FW"]["declared_source_digests"],
                         {"kRNDmubFwSourceSha256": hashlib.sha256(data).hexdigest()})
        self.assertEqual(headers["RN_HAVE_DMUB_FW"]["enforced_policy"], "RN_DMUB_FW_PSP_ONLY")

        dmub_valid = dmub_header.read_text()
        dmub_header.write_text(dmub_valid.replace("#define RN_DMUB_FW_PSP_ONLY 1\n", ""))
        failed = subprocess.run([sys.executable, str(TOOL), "--output", str(result),
                                 "--asic", "Navi 32", "--enabled", "RN_HAVE_GC_FW RN_HAVE_DMUB_FW",
                                 f"RN_HAVE_GC_FW={gc_header}", f"RN_HAVE_DMUB_FW={dmub_header}"],
                                capture_output=True, text=True)
        self.assertEqual(failed.returncode, 1)
        self.assertIn("missing required RN_DMUB_FW_PSP_ONLY=1", failed.stderr)
        dmub_header.write_text(dmub_valid)

        gc_header.write_text(gc_header.read_text().replace(
            next(iter(GC_DECLARED_DIGESTS.values())), "0" * 40))
        failed = subprocess.run([sys.executable, str(TOOL), "--output", str(result),
                                 "--asic", "Navi 32", "--enabled", "RN_HAVE_GC_FW RN_HAVE_DMUB_FW",
                                 f"RN_HAVE_GC_FW={gc_header}", f"RN_HAVE_DMUB_FW={dmub_header}"],
                                capture_output=True, text=True)
        self.assertEqual(failed.returncode, 1)
        self.assertIn("not in the repository allowlist", failed.stderr)

    def test_vcn_manifest_requires_reviewed_identity(self):
        header = self.work / "navi33_vcn_fw.h"
        header.write_text(
            "#define RN_NAVI33_VCN_FW_SOURCE_VERIFIED 1\n" +
            "".join(
                f'static const char {name}[] = "{digest}";\n'
                for name, digest in VCN_DECLARED_DIGESTS.items()
            )
        )
        result = self.work / "vcn.json"
        command = [sys.executable, str(TOOL), "--output", str(result),
                   "--asic", "Navi 33", "--enabled", "RN_HAVE_NAVI33_VCN_FW",
                   f"RN_HAVE_NAVI33_VCN_FW={header}"]
        subprocess.run(command, check=True)
        entry = json.loads(result.read_text())["headers"]["RN_HAVE_NAVI33_VCN_FW"]
        self.assertEqual(entry["declared_source_digests"], VCN_DECLARED_DIGESTS)
        self.assertEqual(entry["enforced_policy"], "RN_NAVI33_VCN_FW_SOURCE_VERIFIED")

        header.write_text(header.read_text().replace(
            VCN_DECLARED_DIGESTS["kRNNavi33VcnSourceSha256"], "f" * 64))
        failed = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(failed.returncode, 1)
        self.assertIn("not in the repository allowlist", failed.stderr)

    def test_external_header_changes_rebuild_both_probes(self):
        compiler = self.work / "compiler.py"
        compiler.write_text(
            "import sys\nfrom pathlib import Path\n"
            "Path(sys.argv[sys.argv.index('-o') + 1]).write_text(' '.join(sys.argv[1:]))\n"
        )
        firmware = self.work / "external"
        firmware.mkdir()
        header = firmware / "psp_fw.h"
        header.write_text("// fixture only\n")
        out = self.work / "out"
        probes = [out / "kern_probe.o", out / "navi33_p4_kern_probe.o"]
        stamp = out / ".firmware-inputs.json"
        command = ["make", f"OUT={out}", f"RN_FW_DIR={firmware}",
                   f"CXX={sys.executable} {compiler}", *map(str, probes)]
        # Use independent make invocations, including when launched by make test.
        env = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS", "MAKEOVERRIDES")}
        subprocess.run(command, cwd=ROOT, env=env, check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(all("-DRN_HAVE_PSP_FW" in path.read_text() for path in probes))
        previous = [path.stat().st_mtime_ns for path in [stamp, *probes]]
        subprocess.run(command, cwd=ROOT, env=env, check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(previous, [path.stat().st_mtime_ns for path in [stamp, *probes]])

        stat = header.stat()
        revised = b"// revised fixture at the original mtime\n"
        header.write_bytes(revised)
        os.utime(header, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        subprocess.run(command, cwd=ROOT, env=env, check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(all(path.stat().st_mtime_ns > before for path, before in zip(probes, previous[1:])))
        self.assertEqual(json.loads(stamp.read_text())["headers"]["RN_HAVE_PSP_FW"]["header_sha256"],
                         hashlib.sha256(revised).hexdigest())

        header.unlink()
        subprocess.run(command, cwd=ROOT, env=env, check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(all("-DRN_HAVE_PSP_FW" not in path.read_text() for path in probes))
        self.assertFalse(json.loads(stamp.read_text())["headers"]["RN_HAVE_PSP_FW"]["included"])


if __name__ == "__main__":
    unittest.main()
