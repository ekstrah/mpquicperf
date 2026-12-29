#!/usr/bin/env python3
import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class PicoperfCongestionProfileTests(unittest.TestCase):
    def test_shared_cubic_rule_comes_before_the_bbr_fallback(self):
        text = (ROOT / "perf.picoquic.h").read_text(encoding="utf-8")
        selector = re.search(
            r"static inline const char \*benchmarkPicoquicCongestionAlgorithmName\(void\)"
            r"\s*\{(?P<body>.*?)\n\}",
            text,
            re.S,
        )
        self.assertIsNotNone(selector)
        body = selector.group("body")
        self.assertLess(body.index("benchmarkCongestionProfileUsesCubic"), body.index('return "bbr";'))
        self.assertIn('return "cubic";', body)


if __name__ == "__main__":
    unittest.main()
