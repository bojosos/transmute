"""Check the objc4 output classifier without launching a guest."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "conformance"))
from suites import objc4


class OutputTests(unittest.TestCase):
    def classify(self, output, code, crashes=False):
        test = objc4.c.Result("objc4/example", "FAIL" if code else "PASS", code, 0, "", output)
        info = {"expected": ["marker"], "crashes": crashes}
        with patch.object(objc4, "expectation", return_value=info):
            return objc4.classify(test, None).status

    def test_marker_before_unexpected_exit(self):
        self.assertEqual(self.classify("marker", 0), "PASS")
        for code in (1, -11, 0xc0000005):
            self.assertEqual(self.classify("marker", code), "FAIL")

    def test_fatal_diagnostic_followed_by_test_failure(self):
        self.assertEqual(self.classify("marker", 1, True), "PASS")
        self.assertEqual(self.classify("marker", 0, True), "FAIL")
        self.assertEqual(self.classify("marker\nBAD: continued", 1, True), "FAIL")


if __name__ == "__main__":
    unittest.main()
