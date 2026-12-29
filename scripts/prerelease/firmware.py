#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Prepare RX 7600 firmware headers for the prerelease kernel build."""

import base64
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
MIRROR = (
    "https://raw.githubusercontent.com/beagleboard/mirror-linux-firmware/"
    "2f411c10e4570d03426d3cb095471aa1120114ab"
)
GITILES = "https://kernel.googlesource.com/pub/scm/linux/kernel/git/firmware/linux-firmware/+"
MIRROR_INPUTS = {
    "gc_11_0_2_pfp.bin": "c9a6a29c8a4351462c57078f18aa8bbb65336180134c17bae92a91f0d7b25c38",
    "gc_11_0_2_me.bin": "fb7b549fc530059a54052dc4bd3adbc84345f79e635b6e5d7c729a6e5b2babee",
    "gc_11_0_2_mec.bin": "31d006c0a7f74a48f71566348a54036a6d6bba91efea3dcbff7e46f908c36960",
    "gc_11_0_2_rlc.bin": "b43eb2fd0600f50a1a5796bc9983d6b39b5c20960234920f5e89cb362193e0b8",
    "gc_11_0_2_imu.bin": "9befca62b0b0cfd252c3df4a9edca295526f4d43821cd99a6326454995a6ca2d",
    "gc_11_0_2_mes_2.bin": "5130178e3c7737a4de02573582beaa9e97f8995c85a2258f67983c655e2bfc17",
    "gc_11_0_2_mes1.bin": "f31cae14768b624af70764bf803be6d7ba6a20393bab8f7feb79b9e659ce80cc",
    "sdma_6_0_2.bin": "217054a65aa5fd8d090b8f88d1d4d321c15dff58468cb1080c5dc8f79b172880",
    "psp_13_0_7_sos.bin": "2470bb355359d5165481d7198485632347e7d15cd2512f431730306fa3e637ce",
}
LINUX_INPUTS = {
    "smu_13_0_7.bin": (
        "7819871f1ff3d2928e434ee47673700ee500a9c2",
        "68ec18bd605e680085c927ff72c609f8c771aff0718d0cfab58a3744dff8e5b7",
    ),
    "vcn_4_0_0.bin": (
        "a2dcb924f0897368b0b4f305cbf9808cdda90ce0",
        "5633a5212d41e1f3932c1e7e630b1f2c8c4d27bc53ce8149c3be75d1d832053c",
    ),
}
LICENSE_NAME = "LICENSE.amdgpu"
LICENSE_SHA256 = "572872598565dc3513470de971a32bf9db301f47afeef3636345eadae33b2eee"


def download(target, url, expected_sha256, *, gitiles=False):
    data = subprocess.check_output([
        "curl", "--fail", "--silent", "--show-error", "--location",
        "--proto", "=https", "--proto-redir", "=https", "--retry", "3",
        "--connect-timeout", "15", "--max-time", "120", "--max-filesize", "1048576",
        url,
    ])
    if gitiles:
        data = base64.b64decode(data, validate=True)
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected_sha256:
        raise ValueError(f"{target.name}: expected SHA-256 {expected_sha256}, got {actual}")
    target.write_bytes(data)
    print(f"Verified {target.name}: {actual}", flush=True)


def generate(work, name, *inputs, options=()):
    subprocess.run(
        [
            sys.executable, "-I", "-B", str(ROOT / "tools" / f"gen_{name}_fw_header.py"),
            *(str(work / item) for item in inputs), str(work / f"{name}_fw.h"), *options,
        ],
        check=True,
    )


def prepare(work, runner_temp):
    for filename, digest in MIRROR_INPUTS.items():
        download(work / filename, f"{MIRROR}/amdgpu/{filename}", digest)
    for filename, (revision, digest) in LINUX_INPUTS.items():
        download(work / filename, f"{GITILES}/{revision}/amdgpu/{filename}?format=TEXT",
                 digest, gitiles=True)
    download(work / LICENSE_NAME, f"{MIRROR}/{LICENSE_NAME}", LICENSE_SHA256)

    for engine in ("pfp", "me", "mec", "rlc", "imu"):
        generate(work, f"navi33_gc_{engine}", f"gc_11_0_2_{engine}.bin")
    generate(work, "navi33_sdma", "sdma_6_0_2.bin")
    generate(work, "navi33_mes", "gc_11_0_2_mes_2.bin", "gc_11_0_2_mes1.bin")
    generate(work, "navi33_vcn", "vcn_4_0_0.bin")
    generate(work, "psp", "psp_13_0_7_sos.bin",
             options=("--expected-sha256", MIRROR_INPUTS["psp_13_0_7_sos.bin"]))
    generate(work, "smu", "smu_13_0_7.bin",
             options=("--target", "navi33", "--expected-sha256", LINUX_INPUTS["smu_13_0_7.bin"][1]))

    headers = sorted(work.glob("*_fw.h"))
    kext_inputs = ROOT / "RedNavi"
    for header in headers:
        installed = kext_inputs / header.name
        if installed.is_symlink() or (installed.exists() and installed.read_bytes() != header.read_bytes()):
            raise ValueError(f"{installed} already exists with different contents; use a clean checkout")
    for header in headers:
        installed = kext_inputs / header.name
        if not installed.exists():
            with installed.open("xb") as output, header.open("rb") as source:
                shutil.copyfileobj(source, output)

    notice = runner_temp / "rednavi-firmware" / LICENSE_NAME
    notice.parent.mkdir(exist_ok=True)
    shutil.copyfile(work / LICENSE_NAME, notice)
    print(f"Prepared {len(headers)} kernel headers. AMD firmware notice: {notice}")


def main():
    runner_temp = os.environ.get("RUNNER_TEMP")
    if not runner_temp:
        raise SystemExit("Set RUNNER_TEMP to an existing temporary directory.")
    runner_temp = Path(runner_temp)
    try:
        with tempfile.TemporaryDirectory(prefix="rednavi-firmware-", dir=runner_temp) as work:
            prepare(Path(work), runner_temp)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"RX 7600 firmware preparation failed: {exc}") from exc


if __name__ == "__main__":
    main()
