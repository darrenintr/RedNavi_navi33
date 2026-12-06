# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

"""Reviewed source identities accepted by local firmware generators.

The pins are metadata only. Vendor firmware and firmware-derived headers stay
local and must not be committed to this repository.
"""

LINUX_FIRMWARE_REPOSITORY = "beagleboard/mirror-linux-firmware"
LINUX_FIRMWARE_COMMIT = "2f411c10e4570d03426d3cb095471aa1120114ab"

# Git blob IDs already reviewed by the chip-specific Navi 33 generators for
# the immutable linux-firmware commit above. Historical Navi 32 GC11.0.3
# inputs do not have reviewed identities and are deliberately absent.
REVIEWED_GC_SOURCE_SETS = {
    ("11_0_2", "6_0_2"): {
        "Pfp": "4d18151728ccc513fbabddec25f58dcccc8eee2a",
        "Me": "768153275be4ea6ff76d68d945d5630de283e3f1",
        "Mec": "48e4b8f68763f21196de71732f319805ec8483dd",
        "Rlc": "062f6da3e670b256d537ef52ee9b9ad44f1e4b8c",
        "Imu": "7d0941dadc1f8ac1584ee763b357604503fca6d9",
        "Mes": "693e5796e64f69d8c79e3ca8180be8c8928d9c26",
        "Mes1": "e10f5a044e93acce3cef5038da4afaff6ad3e6f9",
        "Sdma": "28dd03efcb3a134edcf066d0820d0c2051879525",
    },
}

# Linux firmware 20261019, commit a2dcb924f0897368b0b4f305cbf9808cdda90ce0.
# Both accepted basenames resolve to the same reviewed file identity.
REVIEWED_NAVI33_VCN_SOURCES = {
    basename: {
        "sha256": "5633a5212d41e1f3932c1e7e630b1f2c8c4d27bc53ce8149c3be75d1d832053c",
        "git_blob_sha1": "16a62c5df209f1d28146b17763d09d1124f0e41f",
    }
    for basename in ("vcn_4_0_0.bin", "vcn_4_0_4.bin")
}

GC_DECLARED_DIGESTS = {
    f"kRNGc{name}SourceGitBlobSha1": digest
    for name, digest in REVIEWED_GC_SOURCE_SETS[("11_0_2", "6_0_2")].items()
}
VCN_DECLARED_DIGESTS = {
    "kRNNavi33VcnSourceSha256":
        REVIEWED_NAVI33_VCN_SOURCES["vcn_4_0_0.bin"]["sha256"],
    "kRNNavi33VcnSourceGitBlobSha1":
        REVIEWED_NAVI33_VCN_SOURCES["vcn_4_0_0.bin"]["git_blob_sha1"],
}

# Build manifests compare generated headers with these repository-owned pins.
FIRMWARE_HEADER_DIGEST_ALLOWLIST = {
    "RN_HAVE_GC_FW": (GC_DECLARED_DIGESTS,),
    "RN_HAVE_NAVI33_VCN_FW": (VCN_DECLARED_DIGESTS,),
}
FIRMWARE_HEADER_REQUIRED_MARKERS = {
    "RN_HAVE_GC_FW": "RN_GC_FW_SOURCE_VERIFIED",
    "RN_HAVE_DMUB_FW": "RN_DMUB_FW_PSP_ONLY",
    "RN_HAVE_NAVI33_VCN_FW": "RN_NAVI33_VCN_FW_SOURCE_VERIFIED",
}


def declared_source_digests_allowed(define, declared):
    """Return whether a generated header contains one complete reviewed set."""
    allowed = FIRMWARE_HEADER_DIGEST_ALLOWLIST.get(define)
    return allowed is None or any(
        all(declared.get(name) == digest for name, digest in candidate.items())
        for candidate in allowed
    )
