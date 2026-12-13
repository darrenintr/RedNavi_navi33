# SPDX-License-Identifier: BSD-3-Clause
"""Check that a partial, contaminated or incorrectly attributed run cannot pass as an A/B."""

import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tools import rn_metal_perf_ab as perf


class MetalPerfTest(unittest.TestCase):
    def test_isolated_switches(self):
        with patch.dict(os.environ, RN_VK_DISABLE_IMAGE_CACHE="1", RN_COMPOSITE_ASSET_LAYERS="16",
                        RN_PROFILE_PIPELINE="1", RN_PROFILE_TRACE_FILE="/tmp/other"):
            env = perf.environment("vk", ("img_mem_pool",), False, "SwiftShader")
        self.assertEqual(env["RN_VK_IGNORE_PERF_MARKERS"], "1")
        self.assertEqual(env["RN_VK_DISABLE_IMG_MEM_POOL"], "1")
        self.assertEqual(env["RN_PROFILE_PIPELINE"], "0")
        self.assertEqual(env["RN_PROFILE_GPU_BATCH"], "0")
        self.assertNotIn("RN_VK_DISABLE_IMAGE_CACHE", env)
        self.assertNotIn("RN_COMPOSITE_ASSET_LAYERS", env)
        self.assertNotIn("RN_PROFILE_TRACE_FILE", env)

    def test_verify_child_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sample.log"
            path.write_text(
                "ICD: SwiftShader Device (Subzero)\n"
                "rn_perf_config pid=23 image_cache=1 big_buf_cache=0 img_mem_pool=1 render_area=1 clear_scratch=1\n"
                "rn_perf_icd pid=23 vendor=1ae0 device=c0de file=5:123\n"
                "rn_capture_pressure pid=23 start_ns=10 end_ns=80 profile=active warmup=36 cycles=180 checked=180 failures=0\n"
                "rn_pipeline stage=submit path=render ns=2 bytes=0 pid=23 mono_ns=25 tid=7\n"
                "rn_pipeline stage=submit path=render ns=40 bytes=0 pid=7 mono_ns=65 tid=9\n"
            )
            flags = ("big_buf_cache",)
            log = perf.read_log(path, flags, "SwiftShader", True, "5:123", 180)
            self.assertEqual(perf.stage_totals(log["events"], *log["pressure"])["submit"]["max_ns"], 2)
            for disabled, device, trace, icd, cycles in [
                ((), "SwiftShader", True, "5:123", 180), (flags, "RX 7600", True, "5:123", 180),
                (flags, "SwiftShader", False, "5:123", 180), (flags, "SwiftShader", True, "5:123", 240),
                (flags, "SwiftShader", True, "5:124", 180),
            ]:
                with self.assertRaises(ValueError):
                    perf.read_log(path, disabled, device, trace, icd, cycles)
            valid = path.read_text()
            for field, bad, error in [
                ("warmup=36", "warmup=0", "active pressure"),
                ("checked=180", "checked=179", "active pressure"),
                ("failures=0", "failures=1", "active pressure"),
                ("start_ns=10", "start_ns=80", "pressure interval"),
                ("rn_capture_pressure pid=23", "rn_capture_pressure pid=7", "child PID"),
            ]:
                with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, error):
                    path.write_text(valid.replace(field, bad))
                    perf.read_log(path, flags, "SwiftShader", True, "5:123", 180)

    def test_scene_and_probe_coverage(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "render.log"
            path.write_text(
                "device AMD Radeon RX 7600 (RADV NAVI33)\n"
                "rn_perf_config pid=9 image_cache=1 big_buf_cache=1 img_mem_pool=1 render_area=1 clear_scratch=1\n"
                "rn_perf_icd pid=9 vendor=1002 device=7480 file=1:2\n"
                "rn_compositor_scene pid=9 tid=19 width=1920 height=1080 sublayers=20 warmup=12\n"
            )
            perf.read_log(path, (), "RX 7600", False, "1:2", layers=16)
            with self.assertRaisesRegex(ValueError, "scene"):
                perf.read_log(path, (), "RX 7600", False, "1:2", layers=0)
            path.write_text(path.read_text().replace("7480", "747e"))
            with self.assertRaisesRegex(ValueError, "ICD"):
                perf.read_log(path, (), "RX 7600", False, "1:2", layers=16)
        samples = [{"sample": i, "buffer": 1, "image": 1, "memory": 1, "pass": 1} for i in range(101)]
        log = dict(samples=samples, events=[perf.Event(1, 0, "cache", "image_hit", 0, 1)] * 101)
        perf.switch_stats(log, perf.SWITCHES[1:])
        with self.assertRaisesRegex(ValueError, "image_cache"):
            perf.switch_stats(log, perf.SWITCHES)
        with self.assertRaisesRegex(ValueError, "big_buf_cache"):
            perf.switch_stats(log, ())

    def test_transfer_samples(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "transfers.log"
            lines = [f"rn_nocopy_sample case={case} sample={i} encode_ns=4 complete_ns=9 release_ns={10 + i}\n"
                     for case in perf.TRANSFER_CASES for i in range(perf.TRANSFER_SAMPLES)]
            lines.append("No-copy transfers, pixels and guards: PASS\n")
            path.write_text("".join(lines))
            result = perf.transfer_stats(path)
            self.assertEqual(result["shuffled"]["slowest_sample"], 50)
            self.assertEqual(result["linear4k"]["release"]["p50_ms"], 35 / 1e6)
            for broken in [lines[:-1], lines[1:], [lines[0], *lines[:-2], lines[-1]],
                           [lines[0].replace("complete_ns=9", "complete_ns=2"), *lines[1:]],
                           [lines[0].replace("release_ns=", "rn_pipeline stage=submit release_ns="), *lines[1:]]]:
                with self.assertRaises(ValueError):
                    path.write_text("".join(broken))
                    perf.transfer_stats(path)

    def test_full_pressure_and_clipped_spike(self):
        frames = [dict(frame=0, start_ns=0, render_end_ns=1, drain_end_ns=2000000, end_ns=2000000),
                  dict(frame=1, start_ns=3000000, render_end_ns=5000000, drain_end_ns=47000000, end_ns=47100000)]
        render = dict(frames=frames, events=[perf.Event(43000000, 42000000, "fence_wait", "render", 0, 11),
                                             perf.Event(47000000, 90000000, "writeback", "parallel", 0, 11),
                                             perf.Event(43000001, 2100000, "readback_gpu_sample", "render", 28, 11),
                                             perf.Event(43000002, 38900000, "render_gpu_sample", "render", 0, 11),
                                             perf.Event(50000000, 51000000, "pipeline", "vk_graphics", 0, 22)])
        pressure = dict(pressure=(0, 50000000), events=[perf.Event(48000000, 2000000, "submit", "render", 0, 33)])
        stats = perf.compositor_stats(render, pressure, 2)
        self.assertEqual((stats["p50_ms"], stats["p99_ms"], stats["over_40ms"]), (2, 44.1, 1))
        spike, = stats["slow_frames"]
        self.assertEqual(spike["peaks_ms"], {"fence_wait/render": 40, "pipeline/vk_graphics": 44.1})
        self.assertEqual(spike["peak_tids"], {"fence_wait/render": 11, "pipeline/vk_graphics": 22})
        self.assertEqual(spike["gpu_samples_ms"], {"readback_gpu_sample": 2.1, "render_gpu_sample": 38.9})
        self.assertEqual(stats["stages"]["pipeline/vk_graphics"]["total_ns"], 47100000)
        self.assertEqual(stats["stages"]["writeback"]["total_ns"], 90000000)
        self.assertEqual(spike["pressure_peaks_ms"], {"submit/render": 1.1})
        self.assertEqual(stats["overlap_pressure_stages"]["submit"]["total_ns"], 1100000)
        for window in [(1, 50000000), (0, 47099999)]:
            with self.assertRaisesRegex(ValueError, "full pressure"):
                perf.compositor_stats(render, dict(pressure, pressure=window), 2)
        with self.assertRaisesRegex(ValueError, "incomplete"):
            perf.compositor_stats(render, None, 3)
