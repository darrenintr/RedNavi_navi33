#!/usr/bin/env python3
"""Host-only tests for the pinned GC11.0.2 RS64 ME generator."""
import unittest

if __package__:
    from .navi33_gc_rs64_cases import RS64Cases
else:
    from navi33_gc_rs64_cases import RS64Cases


class Navi33GcMeTests(RS64Cases, unittest.TestCase):
    engine = "me"
    version = 2380
    code_size = 174992
    limit = 262144


if __name__ == "__main__":
    unittest.main()
