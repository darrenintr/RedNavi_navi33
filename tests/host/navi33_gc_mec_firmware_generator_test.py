#!/usr/bin/env python3
"""Host-only tests for the pinned GC11.0.2 RS64 MEC generator."""
import unittest

if __package__:
    from .navi33_gc_rs64_cases import RS64Cases
else:
    from navi33_gc_rs64_cases import RS64Cases


class Navi33GcMecTests(RS64Cases, unittest.TestCase):
    engine = "mec"
    version = 2590
    code_size = 267008
    limit = 1048576


if __name__ == "__main__":
    unittest.main()
