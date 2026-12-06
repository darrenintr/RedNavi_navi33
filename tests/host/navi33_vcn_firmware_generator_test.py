#!/usr/bin/env python3
"""Host-only tests for pinned Navi 33 VCN firmware generation."""
import hashlib
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "navi33_vcn_firmware_generator",
    ROOT / "tools" / "gen_navi33_vcn_fw_header.py",
)
GEN = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GEN)


def synthetic_source(fill=0x5a):
    data = bytearray(64)
    struct.pack_into(
        "<IIHHHHIIII", data, 0,
        len(data), 32, 1, 0, 4, 0, 0x09118037, 16, 32, 0)
    data[32:48] = bytes([fill]) * 16
    return bytes(data)


def identity(data):
    return {
        "sha256": hashlib.sha256(data).hexdigest(),
        "git_blob_sha1": GEN.git_blob_sha1(data),
    }


class Navi33VcnFirmwareGeneratorTests(unittest.TestCase):
    def setUp(self):
        self.saved = GEN.REVIEWED_NAVI33_VCN_SOURCES
        self.addCleanup(self.restore_allowlist)

    def restore_allowlist(self):
        GEN.REVIEWED_NAVI33_VCN_SOURCES = self.saved

    def allow(self, data):
        reviewed = identity(data)
        GEN.REVIEWED_NAVI33_VCN_SOURCES = {
            basename: reviewed for basename in GEN.TARGET_BASENAMES
        }

    def test_reviewed_source_emits_verified_metadata(self):
        data = synthetic_source()
        self.allow(data)
        with tempfile.TemporaryDirectory() as td:
            source = Path(td) / "vcn_4_0_0.bin"
            output = Path(td) / "vcn_fw.h"
            source.write_bytes(data)
            GEN.generate(source, output)
            text = output.read_text()
            self.assertIn("#define RN_NAVI33_VCN_FW_SOURCE_VERIFIED 1", text)
            self.assertIn(identity(data)["sha256"], text)
            self.assertIn(identity(data)["git_blob_sha1"], text)

    def test_one_byte_mutation_is_rejected(self):
        data = synthetic_source()
        self.allow(data)
        mutated = bytearray(data)
        mutated[-1] ^= 1
        with tempfile.TemporaryDirectory() as td:
            source = Path(td) / "vcn_4_0_4.bin"
            output = Path(td) / "vcn_fw.h"
            source.write_bytes(mutated)
            with self.assertRaises(ValueError):
                GEN.generate(source, output)
            self.assertFalse(output.exists())

    def test_same_version_alternate_blob_is_rejected(self):
        reviewed = synthetic_source(0x5a)
        self.allow(reviewed)
        alternate = synthetic_source(0xa5)
        self.assertEqual(
            GEN.parse_vcn_image(reviewed)["fw_version"],
            GEN.parse_vcn_image(alternate)["fw_version"],
        )
        with tempfile.TemporaryDirectory() as td:
            source = Path(td) / "vcn_4_0_0.bin"
            output = Path(td) / "vcn_fw.h"
            source.write_bytes(alternate)
            with self.assertRaises(ValueError):
                GEN.generate(source, output)
            self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
