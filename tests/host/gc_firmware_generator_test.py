#!/usr/bin/env python3
"""Host-only tests for the reviewed legacy GC bundle generator."""
import hashlib
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "gc_firmware_generator", ROOT / "tools" / "gen_gc_fw_header.py")
GEN = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GEN)


def synthetic_sources(directory, gc_fw="11_0_2", sdma_fw="6_0_2"):
    inputs = {}
    for index, (name, filename) in enumerate(
            GEN.source_names(gc_fw, sdma_fw).items()):
        data = bytearray(256)
        struct.pack_into("<I", data, 0, len(data))
        struct.pack_into("<HH", data, 8, 2, 3 if name == "Rlc" else 0)
        data[-1] = index
        (directory / filename).write_bytes(data)
        inputs[name] = bytes(data)
    return inputs


class GcFirmwareGeneratorTests(unittest.TestCase):
    def test_complete_reviewed_set_generates_verified_header(self):
        with tempfile.TemporaryDirectory() as td:
            directory = Path(td)
            inputs = synthetic_sources(directory)
            reviewed = {
                name: GEN.git_blob_sha1(data)
                for name, data in inputs.items()
            }
            saved = GEN.REVIEWED_GC_SOURCE_SETS
            GEN.REVIEWED_GC_SOURCE_SETS = {("11_0_2", "6_0_2"): reviewed}
            try:
                output = directory / "gc_fw.h"
                GEN.generate(directory, output, "11_0_2", "6_0_2")
                text = output.read_text()
                self.assertIn("#define RN_GC_FW_SOURCE_VERIFIED 1", text)
                for name, blob in reviewed.items():
                    self.assertIn(
                        f'#define kRNGc{name}SourceGitBlobSha1 "{blob}"', text)
                    self.assertIn(
                        f'#define kRNGc{name}SourceSha256 "'
                        f'{hashlib.sha256(inputs[name]).hexdigest()}"', text)
            finally:
                GEN.REVIEWED_GC_SOURCE_SETS = saved

    def test_one_byte_mutation_rejected_before_output(self):
        with tempfile.TemporaryDirectory() as td:
            directory = Path(td)
            inputs = synthetic_sources(directory)
            reviewed = {
                name: GEN.git_blob_sha1(data)
                for name, data in inputs.items()
            }
            saved = GEN.REVIEWED_GC_SOURCE_SETS
            GEN.REVIEWED_GC_SOURCE_SETS = {("11_0_2", "6_0_2"): reviewed}
            try:
                path = directory / GEN.source_names("11_0_2", "6_0_2")["Pfp"]
                mutated = bytearray(path.read_bytes())
                mutated[-1] ^= 1
                path.write_bytes(mutated)
                output = directory / "gc_fw.h"
                with self.assertRaises(ValueError):
                    GEN.generate(directory, output, "11_0_2", "6_0_2")
                self.assertFalse(output.exists())
            finally:
                GEN.REVIEWED_GC_SOURCE_SETS = saved

    def test_unreviewed_navi32_set_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            directory = Path(td)
            synthetic_sources(directory, "11_0_3", "6_0_3")
            output = directory / "gc_fw.h"
            with self.assertRaises(ValueError):
                GEN.generate(directory, output, "11_0_3", "6_0_3")
            self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
