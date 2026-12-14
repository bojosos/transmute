"""Check objc4 build recipes and output classification without launching a guest."""
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "conformance"))
from suites import objc4


class RecipeTests(unittest.TestCase):
    def test_foundation_header_scope_preserves_test_flags(self):
        names = {"04-load-image-notification", "05-load-image-notification2",
                 "accessors", "foreach", "literals", "subscripting", "uniquelyref"}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "test").mkdir()
            (root / "runtime").mkdir()
            for name in names | {"Other"}:
                mode = "mrc" if name == "uniquelyref" else "arc"
                (root / "test" / (name + ".m")).write_text(
                    f"// TEST_CONFIG MEM={mode}\n// TEST_CFLAGS -framework Foundation\n")
            ctx = SimpleNamespace(out=root / "out", source=lambda _: root,
                                  clang="clang", cflags=lambda **_: ["-O1"])
            with patch.object(objc4, "run_in", return_value="") as run:
                objc4.build(ctx)
            self.assertEqual(run.call_count, len(names) + 1)
            for invocation in run.call_args_list:
                command, directory = invocation.args
                header = str(objc4.c.HERE / "shims" / "objc4_arc")
                self.assertEqual(header in command, directory.name in names)
                self.assertEqual("-fobjc-arc" in command, directory.name != "uniquelyref")
                self.assertEqual(command[command.index("-framework") + 1], "Foundation")
                self.assertEqual(Path(command[-3]).name, directory.name + ".m")

    def test_arc_layout_recipe_scope_and_filename(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "test").mkdir()
            (root / "runtime").mkdir()
            for name in ("ARCLayouts", "06-ARCLayoutsWithoutWeak", "Other"):
                (root / "test" / (name + ".m")).write_text(
                    "TEST_BUILD\nmkdir -p $T{OBJDIR}\n"
                    r"""$C{COMPILE} '-DNAME=\"example.m\"' example.m""" + "\nEND\n")
            ctx = SimpleNamespace(out=root / "out", source=lambda _: root,
                                  clang="clang", cflags=lambda **_: ["-O1"])
            with patch.object(objc4, "run_in", return_value="") as run:
                objc4.build(ctx)
            self.assertEqual(run.call_count, 3)
            for invocation in run.call_args_list:
                command, directory = invocation.args
                self.assertEqual(command[0], "clang")
                header = str(objc4.c.HERE / "shims" / "objc4_arc")
                if directory.name == "Other":
                    self.assertNotIn(header, command)
                else:
                    self.assertIn(header, command)
                    self.assertIn('-DNAME="example.m"', command)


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

    def test_guest_fault_detail_before_stack_dump(self):
        test = objc4.c.Result("objc4/example", "FAIL", 138, 0, "",
                              "alchemy: guest signal 10 at 0x1234\n  #0 0x1234\n  #1 0x7fffffff0000\n")
        with patch.object(objc4, "expectation", return_value={}):
            result = objc4.classify(test, None)
        self.assertEqual(result.status, "FAIL")
        self.assertEqual(result.detail, "exit 138: alchemy: guest signal 10 at 0x1234")


if __name__ == "__main__":
    unittest.main()
