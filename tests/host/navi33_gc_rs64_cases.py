# SPDX-License-Identifier: BSD-3-Clause
"""Shared cases for the three GC11.0.2 RS64 generator entry points."""
import hashlib
import importlib.util
from pathlib import Path
import struct
import tempfile
from unittest.mock import patch


class RS64Cases:
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        name = f"gen_navi33_gc_{cls.engine}_fw_header"
        script = Path(__file__).resolve().parents[2] / "tools" / (name + ".py")
        spec = importlib.util.spec_from_file_location(name, script)
        cls.gen = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.gen)
        code_off, data_size = 256, 139264
        data_off = code_off + cls.code_size
        image = bytearray(data_off + data_size)
        struct.pack_into("<IIHHHHIIII", image, 0, len(image), 60, 2, 0, 11, 0,
                         cls.version, cls.code_size + data_size, code_off, 0)
        struct.pack_into("<IIIIIII", image, 32, 29, cls.code_size, code_off,
                         data_size, data_off, 12288, 458752)
        image[code_off:data_off] = b"\x23" * cls.code_size
        image[data_off:] = b"\x45" * data_size
        cls.source = bytes(image)

    def test_git_blob(self):
        self.assertEqual(self.gen.git_blob_sha1(b"test"), hashlib.sha1(b"blob 4\0test").hexdigest())

    def test_extract_only_instructions(self):
        self.assertEqual(self.gen.TARGET_BASENAME, f"gc_11_0_2_{self.engine}.bin")
        self.assertEqual(self.gen.REVIEWED_FILE_BYTES, len(self.source))
        self.assertEqual(self.gen.MAX_STAGING_BYTES, self.limit)
        image = self.gen.parse_image(self.source)
        self.assertEqual(image["version"], self.version)
        self.assertEqual(image["code_bytes"], self.code_size)
        self.assertEqual(image["data_bytes"], 139264)
        self.assertEqual(image["code"], b"\x23" * self.code_size)
        self.assertEqual(image["data"], b"\x45" * 139264)
        self.assertEqual((image["start_lo"], image["start_hi"]), (12288, 458752))

    def check_refused(self, name, reason):
        with tempfile.TemporaryDirectory() as td:
            src, dst = Path(td) / name, Path(td) / "out.h"
            src.write_bytes(self.source)
            with self.assertRaisesRegex(ValueError, reason):
                self.gen.generate(src, dst)
            self.assertFalse(dst.exists())

    def test_reject_unpinned_source_even_matching_filename(self):
        self.check_refused(self.gen.TARGET_BASENAME, "source Git blob")

    def test_wrong_filename(self):
        self.check_refused(f"gc_11_0_3_{self.engine}.bin", "wrong firmware basename")

    def test_codegen_with_synthetic_opt_in_test_override(self):
        digest = self.gen.git_blob_sha1(self.source)
        with tempfile.TemporaryDirectory() as td:
            src, dst = Path(td) / self.gen.TARGET_BASENAME, Path(td) / "out.h"
            # Reach layout validation with a synthetic pin, then retry at the same path.
            bad = bytearray(self.source)
            struct.pack_into("<I", bad, 36, self.code_size - 1)
            src.write_bytes(bad)
            dst.write_text("previous")
            with patch.object(self.gen, "REVIEWED_GIT_BLOB_SHA1", self.gen.git_blob_sha1(bad)):
                with self.assertRaisesRegex(ValueError, "unaligned"):
                    self.gen.generate(src, dst)
            self.assertEqual(dst.read_text(), "previous")

            src.write_bytes(self.source)
            with patch.object(self.gen, "REVIEWED_GIT_BLOB_SHA1", digest):
                self.gen.generate(src, dst)
            output = dst.read_text()
        prefix = "kRNNavi33Gc" + self.engine.capitalize()
        self.assertIn(f"RN_NAVI33_GC_{self.engine.upper()}_FW_SOURCE_VERIFIED 1", output)
        self.assertIn(f"{prefix}IpRevision 2u", output)
        self.assertIn(f"{prefix}CodeBytes {self.code_size}u", output)
        self.assertIn(f"{prefix}DataBytes 139264u", output)
        self.assertIn(f'static const char {prefix}SourceGitBlobSha1[] = "{digest}";', output)
        for section in ("Code", "Data"):
            self.assertIn(f"static const unsigned char {prefix}{section}Fw[]", output)

    def check_invalid_field(self, offset, value, fmt="<I"):
        image = bytearray(self.source)
        struct.pack_into(fmt, image, offset, value)
        with self.assertRaises(ValueError):
            self.gen.parse_image(image)

    def test_header_v1_rejected(self):
        self.check_invalid_field(8, 1, "<H")

    def test_wrong_ip_rejected(self):
        self.check_invalid_field(12, 10, "<H")

    def test_bad_code_offset_rejected(self):
        self.check_invalid_field(40, 0)

    def test_overlapping_code_data_rejected(self):
        self.check_invalid_field(48, 4096)

    def test_truncated_rejected(self):
        with self.assertRaises(ValueError):
            self.gen.parse_image(self.source[:-1])

    def test_segment_limits(self):
        # Move the split without overlapping or exceeding the source. ME hits
        # its DMA limit first. PFP and MEC must leave the other segment a word.
        total = len(self.source) - 256
        largest = min(self.limit, total - 4)
        for size in (largest, largest + 4):
            for code in (size, total - size):
                data = total - code
                with self.subTest(code=code, data=data):
                    image = bytearray(self.source)
                    struct.pack_into("<4I", image, 36, code, 256, data, 256 + code)
                    if size == largest:
                        parsed = self.gen.parse_image(image)
                        self.assertEqual((parsed["code_bytes"], parsed["data_bytes"]), (code, data))
                    else:
                        reason = "staging budget" if size > self.limit else "zero"
                        with self.assertRaisesRegex(ValueError, reason):
                            self.gen.parse_image(image)

    def test_excessive_code_rejected(self):
        self.check_invalid_field(36, self.limit + 4096)

    def test_excessive_data_rejected(self):
        self.check_invalid_field(44, self.limit + 4096)
