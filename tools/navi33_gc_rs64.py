# SPDX-License-Identifier: BSD-3-Clause
"""Shared pinned GC11.0.2 RS64 firmware reader and local C header writer."""
import argparse
import hashlib
from pathlib import Path
import struct
from typing import NamedTuple

SOURCE_REPO = "beagleboard/mirror-linux-firmware"
SOURCE_COMMIT = "2f411c10e4570d03426d3cb095471aa1120114ab"


def git_blob_sha1(data):
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def write_array(out, name, data):
    out.write(f"static const unsigned char {name}[] = {{\n")
    for offset in range(0, len(data), 16):
        row = ", ".join(f"0x{byte:02x}" for byte in data[offset:offset + 16])
        out.write(f"    {row},\n")
    out.write("};\n")


class Firmware(NamedTuple):
    engine: str
    file_bytes: int
    max_staging: int
    stack_note: str

    @property
    def basename(self):
        return f"gc_11_0_2_{self.engine.lower()}.bin"

    def parse_image(self, data):
        if len(data) < 60:
            raise ValueError(f"GC RS64 {self.engine} file truncated below header v2.0")
        (file_bytes, header_bytes, vmajor, vminor, ipmajor, ipminor, version,
         common_bytes, common_off, _crc) = struct.unpack_from("<IIHHHHIIII", data)
        if file_bytes != len(data) or file_bytes > self.file_bytes:
            raise ValueError("invalid firmware declared/actual length")
        if (vmajor, vminor) != (2, 0):
            raise ValueError("expected gfx_firmware_header_v2_0 (RS64)")
        # The common header identifies GC 11.0. The blob pin selects 11.0.2.
        if (ipmajor, ipminor) != (11, 0):
            raise ValueError("wrong GC firmware IP major/minor")
        if header_bytes < 60 or common_off < header_bytes:
            raise ValueError("invalid common/GFX header geometry")
        code_bytes, code_off, data_bytes, data_off, lo, hi = struct.unpack_from("<6I", data, 36)
        if (not code_bytes or not data_bytes or
                (common_off | common_bytes | code_bytes | code_off | data_bytes | data_off) & 3):
            raise ValueError("GFX RS64 size/offset is zero or unaligned")
        if (common_off + common_bytes > file_bytes or code_off < common_off or
                code_off + code_bytes > data_off or data_off + data_bytes > file_bytes or
                code_bytes + data_bytes > common_bytes):
            raise ValueError(f"GC {self.engine} code/data segments overlap or exceed source")
        if max(code_bytes, data_bytes) > self.max_staging:
            budget = "absolute" if self.engine == "MEC" else "DMA"
            raise ValueError(f"{self.engine} instruction/data segment exceeds {budget} staging budget")
        return {
            "version": version,
            "code": data[code_off:code_off + code_bytes],
            "data": data[data_off:data_off + data_bytes],
            "code_bytes": code_bytes, "data_bytes": data_bytes,
            "code_offset": code_off, "data_offset": data_off,
            "start_lo": lo, "start_hi": hi,
        }

    def generate(self, source, target, reviewed_blob):
        source = Path(source)
        if source.name != self.basename:
            raise ValueError("wrong firmware basename, refusing another ASIC")
        data = source.read_bytes()
        # The existing MEC CLI also labels source verification failures as ME.
        label = "PFP" if self.engine == "PFP" else "ME"
        if len(data) != self.file_bytes:
            raise ValueError(f"unreviewed {label} source file length")
        actual = git_blob_sha1(data)
        if actual != reviewed_blob:
            raise ValueError(f"unreviewed {label} source Git blob: {actual}; expected "
                             f"{reviewed_blob}; cannot self-pin input")
        image = self.parse_image(data)
        digest = hashlib.sha256(data).hexdigest()
        prefix = f"kRNNavi33Gc{self.engine.capitalize()}"
        with Path(target).open("w", encoding="utf-8") as out:
            out.write(f"// Generated locally from pinned Navi33 GC11.0.2 {self.engine}; DO NOT COMMIT.\n")
            out.write(f"#define RN_NAVI33_GC_{self.engine}_FW_METADATA_V1 1\n")
            out.write(f"#define RN_NAVI33_GC_{self.engine}_FW_SOURCE_VERIFIED 1\n")
            out.write(f"#define {prefix}IpMajor 11u\n")
            out.write(f"#define {prefix}IpMinor 0u\n")
            out.write(f"#define {prefix}IpRevision 2u\n")
            out.write(f"#define {prefix}SourceBytes {len(data)}u\n")
            out.write(f"#define {prefix}Version {image['version']}u\n")
            out.write(f"#define {prefix}CodeBytes {image['code_bytes']}u\n")
            out.write(f"#define {prefix}DataBytes {image['data_bytes']}u\n")
            out.write(f"#define {prefix}StartLo 0x{image['start_lo']:x}u\n")
            out.write(f"#define {prefix}StartHi 0x{image['start_hi']:x}u\n")
            out.write(f'static const char {prefix}SourceSha256[] = "{digest}";\n')
            out.write(f'static const char {prefix}SourceGitBlobSha1[] = "{actual}";\n')
            write_array(out, prefix + "CodeFw", image["code"])
            # Multiple stack commands share one data payload, each with its own PSP type.
            write_array(out, prefix + "DataFw", image["data"])
        print(f"Navi33 GC11.0.2 RS64 {self.engine} v{image['version']}; "
              f"code {image['code_bytes']} B; data {image['data_bytes']} B "
              f"({self.stack_note}); Git blob {actual}; SHA-256 {digest}")


def main(description, generate, argv):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("source")
    parser.add_argument("output")
    args = parser.parse_args(argv)
    generate(args.source, args.output)
