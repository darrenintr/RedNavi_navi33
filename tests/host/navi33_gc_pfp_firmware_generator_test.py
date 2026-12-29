#!/usr/bin/env python3
"""Host-only tests for the pinned GC11.0.2 RS64 PFP generator."""
import unittest

if __package__:
    from .navi33_gc_rs64_cases import RS64Cases
else:
    from navi33_gc_rs64_cases import RS64Cases


class Navi33GcPfpTests(RS64Cases, unittest.TestCase):
    engine = "pfp"
    version = 2520
    code_size = 90976
    limit = 1048576


if __name__ == "__main__":
    unittest.main()
