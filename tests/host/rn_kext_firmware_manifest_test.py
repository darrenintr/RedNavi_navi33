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

    def test_legacy_generators_record_raw_source_digests(self):
        gc_header = self.work / "gc_fw.h"
        dmub_header = self.work / "dmub_fw.h"
        expected_gc = {}
        sources = {name.capitalize(): f"gc_11_0_3_{name}.bin" for name in ("pfp", "me", "mec", "rlc", "imu", "mes1")}
        sources.update(Mes="gc_11_0_3_mes_2.bin", Sdma="sdma_6_0_3.bin")
        for index, (name, filename) in enumerate(sources.items()):
            data = bytearray(256)
            struct.pack_into("<I", data, 0, len(data))
            struct.pack_into("<HH", data, 8, 2, 3 if name == "Rlc" else 0)
            data[-1] = index
            (self.work / filename).write_bytes(data)
            expected_gc[f"kRNGc{name}SourceSha256"] = hashlib.sha256(data).hexdigest()
        environment = dict(os.environ, GC_FW="11_0_3", SDMA_FW="6_0_3")
        subprocess.run([sys.executable, str(ROOT / "tools/gen_gc_fw_header.py"), str(self.work), str(gc_header)],
                       env=environment, check=True, stdout=subprocess.DEVNULL)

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
        self.assertEqual(headers["RN_HAVE_GC_FW"]["declared_source_digests"], expected_gc)
        self.assertEqual(headers["RN_HAVE_DMUB_FW"]["declared_source_digests"],
                         {"kRNDmubFwSourceSha256": hashlib.sha256(data).hexdigest()})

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
