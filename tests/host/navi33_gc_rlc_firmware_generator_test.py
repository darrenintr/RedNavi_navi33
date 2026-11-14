"""Offline admission tests for gc_11_0_2_rlc.bin payload extraction.

Synthetic fixtures must never satisfy generate()'s pinned source hash.
"""
import importlib.util
from pathlib import Path
import re
import struct
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "gen_navi33_gc_rlc_fw_header.py"
SPEC = importlib.util.spec_from_file_location("navi33_rlc_generator", SCRIPT)
M = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(M)


def fixture():
    src = bytearray(1024)
    struct.pack_into("<IIHHHHIIII", src, 0,
                     len(src), 204, 2, 3, 11, 0,
                     12345, 64, 256, 0)
    src[256:320] = bytes(range(64))
    return src


class RlcTests(unittest.TestCase):
    def test_parser_extracts_only_payload(self):
        parsed = M.parse_image(fixture())
        self.assertEqual(parsed["ucode_bytes"], 64)
        self.assertEqual(parsed["ucode_offset"], 256)
        self.assertEqual(parsed["code"], bytes(range(64)))

    def test_supplements_have_distinct_sizes_offsets_and_psp_types(self):
        src = fixture()
        struct.pack_into("<II", src, 132, 32, 400)
        struct.pack_into("<II", src, 164, 64, 448)
        src[400:432] = bytes(range(32))
        parsed = M.parse_image(src)
        self.assertEqual([(p["name"], p["fw_type"], p["size"], p["offset"])
                          for p in parsed["components"]],
                         [("Gpm", 20, 32, 400), ("Dram", 48, 64, 448)])
        self.assertEqual(parsed["components"][0]["data"], bytes(range(32)))

    def test_rejects_truncated_overlapping_or_misaligned_supplements(self):
        for size, offset in ((32, 1000), (32, 256), (32, 205), (33, 400)):
            src = fixture()
            struct.pack_into("<II", src, 132, size, offset)
            with self.subTest(size=size, offset=offset), self.assertRaises(ValueError):
                M.parse_image(src)
        src = fixture()
        struct.pack_into("<II", src, 132, 32, 400)
        struct.pack_into("<II", src, 148, 32, 416)
        with self.assertRaises(ValueError):
            M.parse_image(src)

    def test_rejects_malformed_source(self):
        for field in ("truncated", "version", "ip", "length",
                      "overlap", "unaligned", "zero"):
            src = fixture()
            if field == "truncated":
                src = src[:80]
            elif field == "version":
                struct.pack_into("<H", src, 8, 1)
            elif field == "ip":
                struct.pack_into("<H", src, 12, 12)
            elif field == "length":
                struct.pack_into("<I", src, 0, 111)
            elif field == "overlap":
                struct.pack_into("<I", src, 24, 48)
            elif field == "unaligned":
                struct.pack_into("<I", src, 24, 129)
            elif field == "zero":
                struct.pack_into("<I", src, 20, 0)
            with self.subTest(field=field), self.assertRaises(ValueError):
                M.parse_image(src)

    def test_refuse_unreviewed_payload_or_filename(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / M.SOURCE_NAME
            dest = Path(td) / "out.h"
            src.write_bytes(bytes(M.SOURCE_BYTES))
            with self.assertRaises(ValueError):
                M.generate(src, dest)
            self.assertFalse(dest.exists())
            wrong = Path(td) / "gc_11_0_3_rlc.bin"
            wrong.write_bytes(bytes(M.SOURCE_BYTES))
            with self.assertRaises(ValueError):
                M.generate(wrong, dest)
            self.assertFalse(dest.exists())


class RlcComponentTableTests(unittest.TestCase):
    """The supplemental images of the common header v2.x.

    The offsets are byte positions inside the Linux structs of
    drivers/gpu/drm/amd/amdgpu/amdgpu_ucode.h (common_firmware_header is 32
    bytes; rlc_firmware_header_v2_0 ends at 104, v2_1 at 156, v2_2 at 172 and
    v2_3 at 204), the firmware types are the GFX_FW_TYPE_* values of
    drivers/gpu/drm/amd/amdgpu/psp_gfx_if.h.
    """

    EXPECTED = (
        ("Cntl", 22, 1, 116), ("Gpm", 20, 1, 132),
        ("Srm", 21, 1, 148), ("Iram", 26, 2, 156),
        ("Dram", 48, 2, 164), ("P", 25, 3, 180), ("V", 7, 3, 196),
    )

    def test_component_table_matches_the_linux_layout(self):
        self.assertEqual(M.COMPONENTS, self.EXPECTED)

    def test_minimum_header_bytes_match_the_header_versions(self):
        self.assertEqual(M.MIN_HEADER_BYTES, (104, 156, 172, 204))

    def test_component_fields_do_not_overlap_the_next_struct(self):
        # The pair of fields of a component lives inside the struct of the
        # header version that introduced it: v2_1 spans 104..156, v2_2 spans
        # 156..172 and v2_3 spans 172..204.
        for name, _fw_type, minor, field in M.COMPONENTS:
            with self.subTest(name=name):
                self.assertGreater(minor, 0)
                self.assertLess(minor, len(M.MIN_HEADER_BYTES))
                self.assertGreaterEqual(field, M.MIN_HEADER_BYTES[minor - 1])
                self.assertLessEqual(field + 8, M.MIN_HEADER_BYTES[minor])


class RlcLoadOrderTests(unittest.TestCase):
    """The order in which the driver asks the PSP for the images.

    Linux walks adev->firmware.ucode[] by index and loads each entry with its
    own LOAD_IP_FW, so the order is the order of the AMDGPU_UCODE_ID_* enum
    (amdgpu_ucode.h): CP_MES, CP_MES_DATA, CP_MES1, CP_MES1_DATA, IMU_I,
    IMU_D, then the RLC restore lists, RLC_IRAM, RLC_DRAM, RLC_P, RLC_V and
    RLC_G last, with the autoload right after RLC_G. RLC_RESTORE_LIST_CNTL is
    only loaded when the header gives it a size.
    """

    EXPECTED = (
        "navi33-native-fw-mes-sched-code",
        "navi33-native-fw-mes-sched-data",
        "navi33-native-fw-mes-kiq-code",
        "navi33-native-fw-mes-kiq-data",
        "navi33-native-fw-imu-i",
        "navi33-native-fw-imu-d",
        "navi33-native-fw-rlc-gpm",
        "navi33-native-fw-rlc-srm",
        "navi33-native-fw-rlc-iram",
        "navi33-native-fw-rlc-dram",
        "navi33-native-fw-rlc-p",
        "navi33-native-fw-rlc-v",
        "navi33-native-fw-rlc-g",
    )

    def test_probe_loads_the_images_in_the_linux_order(self):
        source = (Path(__file__).resolve().parents[2] /
                  "RedNavi" / "kern_probe.cpp").read_text(encoding="utf-8")
        found = tuple(re.findall(r'\{"(navi33-native-fw-[a-z0-9-]+)"', source))
        self.assertEqual(found, self.EXPECTED)

    def test_the_generator_emits_the_supplements_in_the_same_order(self):
        names = tuple(name for name, _t, _m, _f in M.COMPONENTS)
        self.assertEqual(names, ("Cntl", "Gpm", "Srm", "Iram", "Dram", "P", "V"))
        # The order of the images the driver loads, once the empty restore
        # list (Cntl) is skipped the way Linux skips it.
        self.assertEqual(names[1:], ("Gpm", "Srm", "Iram", "Dram", "P", "V"))


if __name__ == "__main__":
    unittest.main()
