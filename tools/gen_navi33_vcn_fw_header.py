#!/usr/bin/env python3
"""Generate local Navi 33 VCN 4.0.4 PSP staging bytes (never commit blobs).

Parses AMD's vcn_4_0_0.bin (common_firmware_header v1.0 / v2.0 + VCN payload),
validates IP family 4.0 and 4-byte alignment, and emits a local C header
(RedNavi/navi33_vcn_fw.h, git-ignored) for opt-in VCN 4.0.4 bring-up.

Usage:
    python3 tools/gen_navi33_vcn_fw_header.py \
      /path/to/vcn_4_0_0.bin RedNavi/navi33_vcn_fw.h
"""
import argparse
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from firmware_allowlist import REVIEWED_NAVI33_VCN_SOURCES  # noqa: E402

TARGET_BASENAMES = ("vcn_4_0_0.bin", "vcn_4_0_4.bin")
MAX_STAGING_BYTES = 1 << 20  # 1 MiB isolated staging ceiling


def git_blob_sha1(data):
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def parse_vcn_image(data):
    if len(data) < 32:
        raise ValueError("VCN image is shorter than its 32-byte common header")
    (file_bytes, header_bytes, hvmajor, hvminor, ipmajor, ipminor,
     fw_version, ucode_bytes, array_off, _crc) = struct.unpack_from(
        "<IIHHHHIIII", data, 0)
    if len(data) != file_bytes:
        raise ValueError(
            f"common header file-size mismatch: len={len(data)} header={file_bytes}")
    if (ipmajor, ipminor) != (4, 0):
        raise ValueError(
            f"wrong VCN firmware IP version: {ipmajor}.{ipminor} (expected 4.0)")
    if header_bytes < 32 or array_off < header_bytes:
        raise ValueError("invalid VCN header or ucode array offset")
    if not ucode_bytes or (ucode_bytes & 3) or (array_off & 3):
        raise ValueError("VCN ucode payload must be non-empty and 4-byte aligned")
    if array_off > len(data) or ucode_bytes > len(data) - array_off:
        raise ValueError("VCN ucode payload exceeds file bounds")
    if ucode_bytes > MAX_STAGING_BYTES:
        raise ValueError("VCN ucode payload exceeds 1 MiB staging limit")
    # VCN firmware header version fields match Linux amdgpu_vcn_sw_init:
    # bits 27:24 DEC, 23:20 ENC major, 19:12 ENC minor, 11:0 revision.
    dec_ver = (fw_version & 0x0F000000) >> 24
    enc_maj = (fw_version & 0x00F00000) >> 20
    enc_min = (fw_version & 0x000FF000) >> 12
    rev = fw_version & 0x00000FFF
    return {
        "header_version": (hvmajor, hvminor),
        "ip_version": (ipmajor, ipminor),
        "fw_version": fw_version,
        "dec_ver": dec_ver,
        "enc_maj": enc_maj,
        "enc_min": enc_min,
        "rev": rev,
        "ucode": data[array_off:array_off + ucode_bytes],
        "ucode_off": array_off,
    }


def generate(source, target):
    src = Path(source)
    if src.name not in TARGET_BASENAMES:
        raise ValueError(
            f"unexpected firmware basename {src.name!r}; expected one of {TARGET_BASENAMES}")
    data = src.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    blob_sha1 = git_blob_sha1(data)
    reviewed = REVIEWED_NAVI33_VCN_SOURCES[src.name]
    if digest != reviewed["sha256"] or blob_sha1 != reviewed["git_blob_sha1"]:
        raise ValueError(
            f"unreviewed VCN source identity: SHA-256 {digest}, Git blob "
            f"{blob_sha1}; expected {reviewed['sha256']} and "
            f"{reviewed['git_blob_sha1']}")
    parsed = parse_vcn_image(data)
    ucode = parsed["ucode"]
    out = Path(target)
    with out.open("w", encoding="utf-8") as f:
        f.write("// Locally generated from Navi 33 VCN 4.0.0 firmware; DO NOT COMMIT.\n")
        f.write("#pragma once\n")
        f.write("#define RN_NAVI33_VCN_FW_METADATA_V1 1\n")
        f.write("#define RN_NAVI33_VCN_FW_SOURCE_VERIFIED 1\n")
        f.write("#define kRNNavi33VcnIpMajor 4u\n")
        f.write("#define kRNNavi33VcnIpMinor 0u\n")
        f.write(f"#define kRNNavi33VcnSourceBytes {len(data)}u\n")
        f.write(f"#define kRNNavi33VcnFwVersion 0x{parsed['fw_version']:08x}u\n")
        f.write(f"#define kRNNavi33VcnUcodeBytes {len(ucode)}u\n")
        f.write(f'static const char kRNNavi33VcnSourceSha256[] = "{digest}";\n')
        f.write(f'static const char kRNNavi33VcnSourceGitBlobSha1[] = "{blob_sha1}";\n')
        f.write("static const unsigned char kRNNavi33VcnFw[] = {\n")
        for i in range(0, len(ucode), 16):
            f.write("    " + ", ".join(f"0x{b:02x}" for b in ucode[i:i + 16]) + ",\n")
        f.write("};\n")
    print(f"Navi33 VCN 4.0 fw 0x{parsed['fw_version']:08x} "
          f"(DEC {parsed['dec_ver']}, ENC {parsed['enc_maj']}.{parsed['enc_min']}, rev {parsed['rev']}), "
          f"ucode {len(ucode)} B, SHA-256 {digest}")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("source", help="Path to vcn_4_0_0.bin")
    p.add_argument("output", help="Output header path (e.g. RedNavi/navi33_vcn_fw.h)")
    args = p.parse_args(argv)
    generate(args.source, args.output)


if __name__ == "__main__":
    main()
