# SPDX-License-Identifier: BSD-3-Clause
"""Tests for the FFmpeg input manifest of the Metal bundle (ADA-036)."""

import hashlib
import os
import re
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "tools", "rn_ffmpeg_manifest.sh")


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def make_ffmpeg_tree(base, with_headers=True):
    """A fake FFmpeg install: two versioned libraries and the headers."""
    libdir = os.path.join(base, "lib")
    os.makedirs(libdir)
    for name, content in (("libavutil.58.dylib", b"util-bytes"), ("libavcodec.60.dylib", b"codec-bytes")):
        real = os.path.join(libdir, name + ".real")
        with open(real, "wb") as f:
            f.write(content)
        # The install uses a major-version symlink, like a real FFmpeg.
        os.symlink(name + ".real", os.path.join(libdir, name))
    if with_headers:
        for h in ("libavcodec/avcodec.h", "libavutil/avutil.h"):
            p = os.path.join(base, "include", h)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(b"/* " + h.encode() + b" */")


def run_tool(ffmpeg_dir, have, out):
    return subprocess.run(["sh", TOOL, ffmpeg_dir, str(have), out], capture_output=True, text=True)


class ManifestTest(unittest.TestCase):
    def test_feature_on_manifest_names_inputs(self):
        with tempfile.TemporaryDirectory() as t:
            ff = os.path.join(t, "ffmpeg")
            make_ffmpeg_tree(ff)
            out = os.path.join(t, "manifest.txt")
            r = run_tool(ff, 1, out)
            self.assertEqual(0, r.returncode, r.stderr)
            text = open(out).read()
            self.assertIn("ffmpeg_headers=1", text)
            # Shas match the resolved target bytes, not the symlink.
            self.assertIn("lib name=libavutil.58.dylib major=58 sha256=" + sha256(os.path.join(ff, "lib/libavutil.58.dylib.real")), text)
            self.assertIn("lib name=libavcodec.60.dylib major=60 sha256=" + sha256(os.path.join(ff, "lib/libavcodec.60.dylib.real")), text)
            self.assertIn("header name=libavcodec/avcodec.h sha256=", text)
            self.assertIn("header name=libavutil/avutil.h sha256=", text)

    def test_feature_off_manifest_records_unavailability(self):
        with tempfile.TemporaryDirectory() as t:
            ff = os.path.join(t, "ffmpeg")
            make_ffmpeg_tree(ff)
            out = os.path.join(t, "manifest.txt")
            r = run_tool(ff, 0, out)
            self.assertEqual(0, r.returncode, r.stderr)
            text = open(out).read()
            self.assertIn("ffmpeg_headers=0", text)
            self.assertIn("video=unavailable", text)
            self.assertNotIn("lib name=", text, "feature-off manifest must not list libraries that were not staged")

    def test_deterministic_for_same_inputs(self):
        with tempfile.TemporaryDirectory() as t:
            ff = os.path.join(t, "ffmpeg")
            make_ffmpeg_tree(ff)
            a = os.path.join(t, "a.txt")
            b = os.path.join(t, "b.txt")
            self.assertEqual(0, run_tool(ff, 1, a).returncode)
            self.assertEqual(0, run_tool(ff, 1, b).returncode)
            self.assertEqual(open(a).read(), open(b).read())

    def test_changed_input_changes_manifest(self):
        with tempfile.TemporaryDirectory() as t:
            ff = os.path.join(t, "ffmpeg")
            make_ffmpeg_tree(ff)
            a = os.path.join(t, "a.txt")
            b = os.path.join(t, "b.txt")
            self.assertEqual(0, run_tool(ff, 1, a).returncode)
            with open(os.path.join(ff, "lib/libavcodec.60.dylib.real"), "wb") as f:
                f.write(b"different-codec-bytes")
            self.assertEqual(0, run_tool(ff, 1, b).returncode)
            self.assertNotEqual(open(a).read(), open(b).read())

    def test_no_timestamp_in_manifest(self):
        with tempfile.TemporaryDirectory() as t:
            ff = os.path.join(t, "ffmpeg")
            make_ffmpeg_tree(ff)
            out = os.path.join(t, "manifest.txt")
            self.assertEqual(0, run_tool(ff, 1, out).returncode)
            self.assertIsNone(re.search(r"\b20[0-9]{2}-[01][0-9]-[0-3][0-9]\b", open(out).read()),
                "a timestamp would make same-input builds differ")


class MakefileWiringTest(unittest.TestCase):
    def test_bundle_recipe_generates_manifest(self):
        makefile = open(os.path.join(ROOT, "Makefile")).read()
        self.assertIn("rn_ffmpeg_manifest.sh", makefile)
        self.assertIn("Contents/Resources/vk/ffmpeg-manifest.txt", makefile)


if __name__ == "__main__":
    unittest.main()
