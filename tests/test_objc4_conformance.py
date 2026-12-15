"""Check conformance gates, recipes and classification, plus configured guest exceptions."""
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "conformance"))
import fetch_sources
from suites import _darwintest, objc4


class ConformanceSources(unittest.TestCase):
    def test_retry_uses_fresh_staging_and_publishes_only_verified_commit(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            target = root / "pinned"
            entry = dict(git="unused", commit="a" * 40, tree_sha256=fetch_sources.tree_digest(root))
            attempts = []

            def git(command, **kwargs):
                self.assertFalse(target.exists())
                if "clone" in command:
                    staging = Path(command[-1])
                    staging.mkdir()
                    (staging / ".git").mkdir()
                    attempts.append(staging)
                    if len(attempts) == 1:
                        (staging / "partial").touch()
                        return SimpleNamespace(returncode=128, stderr="Failed to connect to upstream")
                    self.assertFalse(attempts[0].exists())
                return SimpleNamespace(returncode=0, stdout=entry["commit"])

            with patch.object(fetch_sources.subprocess, "run", side_effect=git), \
                    patch.object(fetch_sources.time, "sleep") as pause:
                self.assertIsNone(fetch_sources.fetch("test", entry, target))
                pause.assert_called_once()
            self.assertEqual(len(attempts), 2)
            self.assertEqual(list(root.iterdir()), [target])
            self.assertTrue((target / "src").is_dir())
            self.assertIn(entry["commit"], (target / "SHA256").read_text())

    def test_pin_mismatch_is_final_and_leaves_no_source_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "pinned"
            response = io.BytesIO(b"unexpected archive")
            response.headers = {}
            with patch.object(fetch_sources.urllib.request, "urlopen", return_value=response) as download:
                error = fetch_sources.fetch("test", dict(url="unused/archive.tar.gz", sha256="0" * 64), target)
            self.assertIn("SHA-256 mismatch", error)
            download.assert_called_once()
            self.assertFalse(target.exists())


class ConformanceInventory(unittest.TestCase):
    def test_summary_matches_names_without_rewriting_native_baselines(self):
        c = objc4.c
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            ctx = SimpleNamespace(out=root)
            args = SimpleNamespace(macos_results=root, summary_only=True)
            mine = c.results_path(ctx, "sample")
            mine.parent.mkdir()
            native = root / "sample.json"
            cases = ["same", "failed", "unbuilt", "skipped", "absent"]
            native.write_text(json.dumps([dict(name=name, status="PASS") for name in cases]))
            mine.write_text(json.dumps([dict(name=name, status=status) for name, status in (
                ("same", "PASS"), ("failed", "FAIL"), ("unbuilt", "BUILD"), ("skipped", "SKIP"), ("extra", "PASS"))]))
            with patch.object(c, "HERE", root), patch("sys.stdout", new_callable=io.StringIO) as stdout:
                c.cmd_compare(ctx, "sample", None, args)
            output = stdout.getvalue()
            self.assertIn("matched 1/5 native passes (20.0%)", output)
            for gap in ("FAIL (1): failed", "BUILD (1): unbuilt", "SKIP (1): skipped", "MISSING (1): absent"):
                self.assertIn(gap, output)
            self.assertFalse((root / "baseline").exists())
            native.write_text(json.dumps([dict(name="user", status="PASS")] * 2))
            with self.assertRaisesRegex(SystemExit, "duplicate result"):
                c.cmd_compare(ctx, "sample", None, args)

    def test_quick_gate_requires_discovered_passes_and_honors_intentional_exclusions(self):
        c = objc4.c
        ctx = SimpleNamespace(jobs=1, gate=[])
        args = SimpleNamespace(quick=True, filter="^case/", verbose=False)
        names = ["case/required", "case/missing", "case/explicit", "unselected"]
        baseline = {name: {"expected": "PASS"} for name in names}
        rules = [(re.compile("case/explicit"), "skip", "host requirement", None)]
        tests = [c.Test(name, Path("unused")) for name in ("case/required", "case/explicit")]
        ctx.run_test = lambda t: c.Result(t.name, "SKIP", None, 0, t.skip or "unexpected", "")
        with patch.object(c, "load_baseline", return_value=baseline), patch.object(c, "ci_rules", return_value=rules), \
                patch.object(c, "load_tests", return_value=tests), patch.object(c, "save_results"):
            c.cmd_gate(ctx, "sample", None, args)
        rows = {r["test"]: (r["status"], r["verdict"]) for r in ctx.gate[0][1]}
        self.assertEqual(rows, {"case/required": ("SKIP", "regression"), "case/missing": ("MISSING", "regression"),
                                "case/explicit": ("SKIP", "skipped")})


class DarwinTestVerdicts(unittest.TestCase):
    def test_require_the_selected_case_to_finish(self):
        for output, expected in (
                ("[PASS] helper\n", "FAIL"),
                ("[PASS] main_extra\n", "FAIL"),
                ("printf = 0[PASS] main\n", "FAIL"),
                ("printf = 0\n[PASS] main\n", "PASS"),
                ("[SKIP] helper: unavailable\n[PASS] main\n", "PASS"),
                ("[PASS] helper\n[SKIP] main: unavailable\n", "SKIP")):
            with self.subTest(output=output):
                result = objc4.c.Result("libc_apple/file/main", "PASS", 0, 0, "", output)
                self.assertEqual(_darwintest.classify(result, None).status, expected)


class HeaderRecipeTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="objc4 sdk checks ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.testdir = self.root / "test"
        self.sdk = self.root / "runtime/include/objc"
        self.testdir.mkdir()
        self.sdk.mkdir(parents=True)
        (self.sdk / "objc.h").write_text('#include "objc-api.h"\n#include <stddef.h>\n')
        (self.sdk / "objc-api.h").write_text("#include <objc/objc.h>\n")
        self.ctx = SimpleNamespace(out=self.root / "out", source=lambda _: self.root,
                                   clang="clang", clangxx="clang++", cflags=lambda **_: ["-O1"])

    def header_case(self, name):
        helper = name.split("-", 1)[1] + ".sh"
        (self.testdir / helper).write_text(
            "CFLAGS='-fsyntax-only -Wno-unused-function -D_OBJC_PRIVATE_H_'\n"
            "for STDC in '99' '11' ; do\nfor STDCXX in '98' '03' '11' '14' '17' ; do\n")
        (self.testdir / "defines.expected").write_text("#define OBJC_API_VERSION\n")
        config = "TEST_CONFIG MEM=mrc LANGUAGE=c\n" if name == "00-defines" else ""
        (self.testdir / (name + ".c")).write_text(
            config + "TEST_BUILD\n$DIR/" + helper + " '$C{TESTINCLUDEDIR}' '$C{TESTLOCALINCLUDEDIR}' "
            "'$C{COMPILE_C}' '$C{COMPILE_CXX}' '$C{COMPILE_M}' '$C{COMPILE_MM}' '$VERBOSE'\n"
            f"$C{{COMPILE_C}} $DIR/{name}.c -o {name}.exe\nEND\n")

    def check(self, compiler):
        with patch.object(objc4.c, "REPO", self.root), patch.object(objc4.subprocess, "run", side_effect=compiler) as run:
            case, = objc4.build(self.ctx)
        self.assertFalse(case.exe.exists())
        result = objc4.c.Context.run_test(self.ctx, case)
        self.assertIn(result.status, ("SKIP", "BUILD"))
        self.assertIsNone(result.exit_code)
        return result, run

    def test_exact_macro_difference_and_no_runtime_credit(self):
        self.header_case("00-defines")

        def compiler(cmd, **kwargs):
            self.assertIn("-dM", cmd)
            self.assertIn("-D_OBJC_PRIVATE_H_", cmd)
            self.assertNotIn("-fobjc-arc", cmd)
            self.assertIn("#include <stddef.h>", kwargs["input"])
            self.assertNotIn("objc", kwargs["input"])
            output = "#define BASE 1\n"
            if str(self.sdk / "objc.h") in cmd:
                output += "#define OBJC_API_VERSION 2\n"
            return SimpleNamespace(returncode=0, stderr="", stdout=output)

        result, calls = self.check(compiler)
        self.assertEqual(calls.call_count, 36)
        self.assertEqual(result.status, "SKIP")
        self.assertIn("BOILERPLATE", result.detail)

    def test_empty_or_unexpected_macro_set_is_a_build_failure(self):
        self.header_case("00-defines")
        for extra, message in (("", "no objc macro output"), ("#define OBJC_UNLISTED 1\n", "OBJC_UNLISTED")):
            with self.subTest(extra=extra):
                def compiler(cmd, **kwargs):
                    return SimpleNamespace(returncode=0, stderr="", stdout=extra if str(self.sdk / "objc.h") in cmd else "")
                result, _ = self.check(compiler)
                self.assertEqual(result.status, "BUILD")
                self.assertIn(message, result.detail)

    def test_standalone_matrix_uses_our_headers(self):
        self.header_case("01-headers")
        result, run = self.check(lambda *a, **kw: SimpleNamespace(returncode=0, stderr="", stdout=""))
        self.assertEqual(result.status, "SKIP")
        modes = set()
        for call in run.call_args_list:
            cmd = call.args[0]
            language = cmd[cmd.index("-x") + 1]
            modes.add((language, next(flag for flag in cmd if flag.startswith("-std="))))
            self.assertEqual("-fobjc-arc" in cmd, language.startswith("objective-"))
            self.assertIn("-nostdlibinc", cmd)
            self.assertIn(str(self.sdk / "objc-api.h"), cmd)
            self.assertIn(str(self.sdk / "objc.h"), cmd)
            self.assertNotIn(str(self.ctx.out / "objc4/inc"), cmd)
        self.assertEqual(len(modes), 18)
        self.assertIn(("c++", "-std=c++03"), modes)
        self.assertIn(("objective-c++", "-std=c++98"), modes)
        self.assertIn(("objective-c", "-std=gnu17"), modes)

    def test_warning_filter_requires_complete_sdk_and_preserves_compiler_errors(self):
        (self.testdir / "includes.c").write_text("#include <objc/objc.h>\n#include <objc/hashtable2.h>\n")
        (self.testdir / "include-warnings.c").write_text(
            "TEST_BUILD\n$C{COMPILE} $DIR/include-warnings.c -o include-warnings.exe "
            "-Wsystem-headers -Weverything -Wno-undef 2>&1 | grep -v 'In file' | grep objc || true\nEND\n")
        result, run = self.check(None)
        run.assert_not_called()
        self.assertIn("hashtable2.h", result.detail)
        (self.sdk / "hashtable2.h").write_text("typedef struct NXHashTable NXHashTable;\n")
        for code, line, status in ((0, "In file included from objc/objc.h:\nstdio.h: warning", "SKIP"),
                                   (0, "types.h: warning: macro redefined\nobjc/objc.h: note: previous definition", "BUILD"),
                                   (0, "objc/objc.h: warning", "BUILD"), (1, "stdio.h: error", "BUILD")):
            with self.subTest(code=code, line=line):
                result, run = self.check(lambda *a, **kw: SimpleNamespace(returncode=code, stderr=line, stdout=""))
                self.assertEqual(result.status, status)
                if status == "SKIP":
                    self.assertEqual(run.call_count, 6)
                elif ": note:" in line:
                    self.assertIn("types.h: warning: macro redefined", result.detail)
                cmd = run.call_args.args[0]
                self.assertIn("-Wsystem-headers", cmd)
                self.assertIn("-Weverything", cmd)
                self.assertTrue(cmd[-1].endswith("include-warnings.c"))

    def test_import_audit_never_uses_a_link_stub(self):
        (self.testdir / "imports.c").write_text("TEST_BUILD\n$C{XCRUN} nm $C{TESTLIB}\nEND\n")
        result, run = self.check(None)
        run.assert_not_called()
        self.assertEqual(result.status, "SKIP")
        self.assertIn("libobjc.A.dylib", result.detail)


class RecipeTests(unittest.TestCase):
    def test_future_uses_mrc_and_only_replaces_the_helper_linker_selection(self):
        with tempfile.TemporaryDirectory(prefix="objc4 recipes ") as temp:
            root = Path(temp)
            (root / "test").mkdir()
            (root / "runtime").mkdir()
            helper = ("$C{COMPILE} $DIR/input.m -DKEEP=1 -dynamiclib -ld_classic "
                      "-install_name $T{DYLIBDIR}/future2.dylib -o future2.dylib\n")
            (root / "test/future.m").write_text(
                "TEST_BUILD\n" + helper + "$C{COMPILE} $DIR/main.m -x none support.dylib -o future.exe\nEND\n")
            (root / "test/other.m").write_text("TEST_BUILD\n" + helper + "END\n")
            ctx = SimpleNamespace(out=root / "out", source=lambda _: root,
                                  clang="clang", cflags=lambda **_: ["-O1"])
            with patch.object(objc4, "run_in", return_value="") as run, \
                    patch.object(objc4, "verify_future_layout", return_value="missing classref") as verify:
                cases = {test.name: test for test in objc4.build(ctx)}
            future = cases["objc4/future"]
            verify.assert_called_once_with(future.exe, future.cwd / "future2.dylib")
            self.assertEqual(future.build_error, "missing classref")
            self.assertFalse(cases["objc4/other"].build_error)
            self.assertEqual(run.call_count, 3)
            for invocation in run.call_args_list:
                command, directory = invocation.args
                self.assertIn("-fuse-ld=lld", command)
                self.assertEqual("-fobjc-arc" in command, directory.name == "other")
                self.assertEqual("-ld_classic" in command, directory.name == "other")
                if "-dynamiclib" in command:
                    self.assertIn("-DKEEP=1", command)
                    self.assertIn("@loader_path/future2.dylib", command)
                    if directory.name == "future":
                        self.assertIn((ctx.out / "objc4/test/input.m").as_posix(), command)
                else:
                    self.assertEqual(command[-5:], ["-x", "none", "support.dylib", "-o", "future.exe"])

    @unittest.skipUnless(os.environ.get("ALCHEMY_CONFORMANCE_OUT"), "needs the conformance build")
    def test_future_requires_the_linked_sub1_class_reference(self):
        directory = Path(os.environ["ALCHEMY_CONFORMANCE_OUT"]) / "objc4/build/future"
        executable = directory / "future.exe"
        self.assertEqual(objc4.verify_future_layout(executable, directory / "future2.dylib"), "")
        # The real support library defines TestRoot but cannot supply Sub1.
        self.assertIn("Sub1", objc4.verify_future_layout(executable, directory / "future0.dylib"))

    def test_unload_mrc_recipe_and_relocated_helpers(self):
        with tempfile.TemporaryDirectory(prefix="objc4 recipe's ") as temp:
            root = Path(temp)
            (root / "test").mkdir()
            (root / "runtime").mkdir()
            bundle = "$C{COMPILE}   $DIR/unload2.m -o unload2.bundle -bundle $C{FORCE_LOAD_ARCLITE} -L. -lunload5\n"
            (root / "test/unload.m").write_text(
                "// TEST_ENV XPC_SERVICES_UNAVAILABLE=1\nTEST_BUILD\n"
                "$C{COMPILE} $DIR/unload5.m -o libunload5.dylib -dynamiclib -install_name /usr/lib/libz.1.dylib\n"
                "$C{COMPILE} $DIR/unload4.m -o unload4.dylib -dynamiclib\n"
                "$C{COMPILE_C} $DIR/unload3.c -o unload3.dylib -dynamiclib\n" + bundle +
                "$C{COMPILE} $DIR/unload.m -o unload.exe -framework Foundation\nEND\n")
            (root / "test/other.m").write_text("TEST_BUILD\n" + bundle + "END\n")
            ctx = SimpleNamespace(out=root / "out", source=lambda _: root,
                                  clang="clang", cflags=lambda **_: ["-O1"])

            def emit(command, directory):
                (directory / command[command.index("-o") + 1]).touch()
                return ""

            with patch.object(objc4, "run_in", side_effect=emit) as run, \
                    patch.object(objc4, "verify_unload_layout", return_value="") as verify, \
                    patch("sys.stdout", new_callable=io.StringIO):
                objc4.c.cmd_build(ctx, "objc4", objc4, None)
            build = ctx.out / "objc4/build/unload"
            verify.assert_called_once_with(build)
            outputs = ["libunload5.dylib", "unload4.dylib", "unload3.dylib", "unload2.bundle", "unload.exe"]
            self.assertEqual(run.call_count, len(outputs))
            for invocation, output, source in zip(run.call_args_list, outputs,
                                                   ["unload5.m", "unload4.m", "unload3.c", "unload2.m", "unload.m"]):
                command, directory = invocation.args
                self.assertEqual(directory, build)
                self.assertEqual(command[command.index("-o") + 1], output)
                self.assertEqual(command[command.index("-x") + 1], "c" if source.endswith(".c") else "objective-c")
                self.assertIn((ctx.out / "objc4/test" / source).as_posix(), command)
                self.assertNotIn("-fobjc-arc", command)
                self.assertNotIn("$C{FORCE_LOAD_ARCLITE}", command)
            self.assertEqual(run.call_args_list[0].args[0][-2:], ["-install_name", "/usr/lib/libz.1.dylib"])
            self.assertEqual(run.call_args_list[3].args[0][-3:], ["-bundle", "-L.", "-lunload5"])
            self.assertEqual(run.call_args_list[4].args[0][-2:], ["-framework", "Foundation"])

            ctx.out = ctx.out.rename(root / "native run")
            tests = {test.name: test for test in objc4.c.load_tests(ctx, "objc4")}
            self.assertTrue(tests["objc4/other"].skip)
            unload = tests["objc4/unload"]
            self.assertFalse(unload.skip or unload.build_error)
            self.assertEqual(unload.env["XPC_SERVICES_UNAVAILABLE"], "1")
            self.assertEqual(unload.exe, unload.cwd / "unload.exe")
            self.assertEqual({p.name for p in unload.cwd.iterdir()}, set(outputs))

    def test_unload_rejects_empty_arc_program_and_missing_bundle(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            (directory / "unload.exe").touch()
            imports = []
            main = SimpleNamespace(filetype=2, symbols=lambda: (imports, []))
            with patch.object(objc4, "macho_reader", return_value=SimpleNamespace(MachO=lambda _: main)):
                self.assertIn("MRC", objc4.verify_unload_layout(directory))
                imports.extend((name, "flat", False) for name in ("_dlopen", "_dlclose", "_objc_copyImageNames"))
                self.assertIn("unload2.bundle", objc4.verify_unload_layout(directory))

    @unittest.skipUnless(os.environ.get("ALCHEMY_CONFORMANCE_OUT"), "needs the conformance build")
    def test_unload_requires_all_five_real_mach_o_outputs(self):
        ctx = SimpleNamespace(out=Path(os.environ["ALCHEMY_CONFORMANCE_OUT"]))
        test = next(t for t in objc4.c.load_tests(ctx, "objc4") if t.name == "objc4/unload")
        self.assertFalse(test.skip, test.skip)
        self.assertFalse(test.build_error, test.build_error)
        self.assertEqual(objc4.verify_unload_layout(test.cwd), "")

    def test_guest_paths_survive_changing_to_the_case_directory(self):
        ctx = objc4.c.Context(SimpleNamespace(command="run", sources="sources", out="out", native=False,
                                              jobs=1, alchemy="bin/alchemy-fx", llvm_source="llvm",
                                              runtime_dir=["guest-libs"]))
        guest = objc4.c.Test("objc4/example", ctx.out / "build/example.exe")
        with patch.object(ctx, "guest_root", return_value=ctx.out / "root"):
            self.assertEqual(ctx.guest_command(guest), [
                str(Path.cwd() / "bin/alchemy-fx"), "--runtime-dir", str(Path.cwd() / "guest-libs"),
                "--root", str(Path.cwd() / "out/root"), str(Path.cwd() / "out/build/example.exe")])
        self.assertEqual(ctx.cxx_link_flags(), [str(ctx.sysroot / "usr/lib/libc++.tbd")])

    def test_explicit_cxx_library_precedes_source_language(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "test").mkdir()
            (root / "runtime").mkdir()
            (root / "test" / "example.mm").write_text("// TEST_CONFIG MEM=mrc\n")
            ctx = SimpleNamespace(out=root / "out", source=lambda _: root,
                                  clangxx="clang++", cflags=lambda **_: ["-O1"],
                                  cxx_link_flags=lambda: ["sysroot/usr/lib/libc++.tbd"])
            with patch.object(objc4, "run_in", return_value="") as run:
                objc4.build(ctx)
            command, _ = run.call_args.args
            self.assertEqual(command[0], "clang++")
            self.assertIn("-nostdlib++", command)
            self.assertLess(command.index("sysroot/usr/lib/libc++.tbd"), command.index("-x"))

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
    def test_unload_rejects_arc_warning_even_with_success_marker(self):
        with patch.object(objc4, "expectation", return_value={}):
            for output, status in (("OK: unload.m\n", "PASS"),
                                   ("WARN: rdar://11368528 confused by Foundation\nOK: unload.m\n", "FAIL")):
                result = objc4.c.Result("objc4/unload", "PASS", 0, 0, "", output)
                self.assertEqual(objc4.classify(result, None).status, status)

    def test_run_output_preserves_indentation_and_requires_the_whole_transcript(self):
        source = "TEST_RUN_OUTPUT\nClasses:\n  A\n  B\n\nOK: example\nEND\n"
        expected = objc4.multiline("TEST_RUN_OUTPUT", source)
        exact = "Classes:\n  A\n  B\n\nOK: example"
        self.assertEqual(expected, [exact])
        info = {"expected": expected}
        with patch.object(objc4, "expectation", return_value=info):
            for output, status in ((exact, "PASS"), (exact + "\n", "PASS"),
                                   (exact.replace("  ", ""), "FAIL"),
                                   ("unexpected\n" + exact, "FAIL"),
                                   (exact + "\nunexpected", "FAIL")):
                case = objc4.c.Result("objc4/example", "PASS", 0, 0, "", output)
                self.assertEqual(objc4.classify(case, None).status, status, output)

    def test_commented_output_directives_keep_required_evidence(self):
        source = ("// TEST_RUN_OUTPUT_FILTER optional (weak )?layout\n"
                  "/* TEST_RUN_OUTPUT\nrequired diagnostic\nOK: example.m\nEND */\n")
        info = objc4.run_expectations(source)
        self.assertEqual(info["expected"], ["required diagnostic\nOK: example.m"])
        self.assertEqual(info["output_filter"], "optional (weak )?layout")
        with patch.object(objc4, "expectation", return_value=info):
            for output, status in (
                ("required diagnostic\noptional weak layout\nOK: example.m\n", "PASS"),
                ("optional layout\nOK: example.m\n", "FAIL"),
                ("required diagnostic\nBAD: optional layout\nOK: example.m\n", "FAIL"),
            ):
                case = objc4.c.Result("objc4/example", "PASS", 0, 0, "", output)
                self.assertEqual(objc4.classify(case, None).status, status, output)

    def test_classify_before_abbreviating_the_artifact(self):
        output = "objc[22]: RAW ISA: first\n" + "objc[22]: RAW ISA: more\n" * 400 + "OK: example\n"
        info = {"expected": [r"objc\[22\]: RAW ISA: first\n(.* RAW ISA: .*\n)*OK: example"]}
        for prefix, status in (("", "PASS"), ("BAD: earlier failure\n", "FAIL")):
            result = objc4.c.Result("objc4/example", "PASS", 0, 0, "", prefix + output)
            ctx = SimpleNamespace(run_test=lambda _: result)
            with patch.object(objc4, "expectation", return_value=info):
                verdict = objc4.c.run_one(ctx, objc4, None)
            self.assertEqual(verdict.status, status)
            self.assertEqual(verdict.output, prefix + output)
            self.assertFalse(verdict.output_truncated)

    def test_abort_before_main_requires_the_exact_runtime_diagnostic(self):
        body = "Superclass of Widget at 0x10 in demo.exe is missing"
        line = "objc[17]: " + body
        echoed = line + "\nalchemy: " + body
        info = {"expected": [r"objc\[[0-9]+\]: " + body], "crashes": False}
        with patch.object(objc4, "expectation", return_value=info):
            for name in ("rootMissingCategoryClass", "rootMissingSuperclass"):
                for code, text, expected in ((-6, line, "PASS"), (1, echoed, "PASS"),
                                             (0, line, "FAIL"), (-11, line, "FAIL"),
                                             (1, "alchemy: " + body, "FAIL"),
                                             (1, line + "\nalchemy: other failure", "FAIL"),
                                             (1, line + "\nBAD: continued", "FAIL"),
                                             (1, echoed + "\nextra", "FAIL")):
                    case = objc4.c.Result("objc4/" + name, "FAIL", code, 0, "", text)
                    self.assertEqual(objc4.classify(case, None).status, expected, (name, code, text))
            ordinary = objc4.c.Result("objc4/ordinary", "FAIL", 1, 0, "", echoed)
            self.assertEqual(objc4.classify(ordinary, None).status, "FAIL")

    def test_long_log_includes_earliest_failure_and_final_summary(self):
        prefix = "[PASS] ok\n" * 800
        summary = "[FAIL] parser: 1 failure(s)\n"
        detail = "[FAIL] rounding input 0x1.fffffffffffffp-1023\n"
        output = objc4.c.output_excerpt(prefix + detail + prefix + summary)
        self.assertIn(detail, output)
        self.assertTrue(output.endswith(summary))
        self.assertLessEqual(len(output), 4000)
        self.assertEqual(objc4.c.output_excerpt(prefix), prefix[-4000:])
        long_input = "[FAIL] strtod: input " + "9" * 2500 + " actual=0x1 expected=0x0\n"
        output = objc4.c.output_excerpt(long_input + prefix + summary)
        self.assertIn("[FAIL] strtod: input ", output)
        self.assertIn("actual=0x1 expected=0x0", output)
        self.assertTrue(output.endswith(summary))
        self.assertLessEqual(len(output), 4000)

    def classify(self, output, code, crashes=False):
        test = objc4.c.Result("objc4/example", "FAIL" if code else "PASS", code, 0, "", output)
        info = {"expected": ["marker"], "crashes": crashes}
        with patch.object(objc4, "expectation", return_value=info):
            return objc4.classify(test, None).status

    def test_marker_before_unexpected_exit(self):
        self.assertEqual(self.classify("marker", 0), "PASS")
        for code in (1, -11, 0xc0000005):
            self.assertEqual(self.classify("marker", code), "FAIL")

    def test_child_halt_requires_the_exact_transcript_and_a_successful_parent(self):
        info = {"crashes": True, "expected": [
            "objc\\[\\d+\\]: expected child diagnostic\nobjc\\[\\d+\\]: HALTED\nOK: example\\.m"]}
        output = "objc[312]: expected child diagnostic\nobjc[312]: HALTED\nOK: example.m\n"
        with patch.object(objc4, "expectation", return_value=info):
            for code, text, expected in (
                (0, output, "PASS"), (1, output, "FAIL"), (-6, output, "FAIL"),
                (0, output.split("OK:")[0], "FAIL"),
                (0, output.replace("objc[312]: HALTED\n", ""), "FAIL"),
                (0, "OK: example.m\n", "FAIL"), (0, output + "BAD: unexpected return\n", "FAIL"),
                (0, output.replace("OK: example.m", "OK: helper.m"), "FAIL"),
                (0, "unexpected output\n" + output, "FAIL"),
            ):
                result = objc4.c.Result("objc4/example", "FAIL" if code else "PASS", code, 0, "", text)
                self.assertEqual(objc4.classify(result, None).status, expected, (code, text))

    def test_upstream_line_filters_preserve_failures_and_pattern_spacing(self):
        test = objc4.c.Result("objc4/example", "PASS", 0, 0, "", "OK: example.m\nVERBOSE: 200\n")
        with patch.object(objc4, "expectation", return_value={}):
            self.assertEqual(objc4.classify(test, None).status, "PASS")
        info = {"expected": [r"original\n\nOK: example"], "output_filter": r".*inherited.*"}
        with patch.object(objc4, "expectation", return_value=info):
            test.output = "original\nignored (inherited)\n\nOK: example\n"
            self.assertEqual(objc4.classify(test, None).status, "PASS")
            test.output += "BAD: inherited marker missing\n"
            self.assertEqual(objc4.classify(test, None).status, "FAIL")
            test.output, test.status = "original\nother output\n\nOK: example\n", "PASS"
            self.assertEqual(objc4.classify(test, None).status, "FAIL")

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


@unittest.skipUnless(os.environ.get("ALCHEMY_CONFORMANCE_OUT"), "needs the conformance build and guest LLVM")
class ExceptionTests(unittest.TestCase):
    def test_guest_exception_runtime(self):
        # Reuse the project's CMake fixture. Keep it out of the Apple suite
        # counts and exercise both normal libobjc loads and explicit dylibs.
        c = objc4.c
        out = Path(os.environ["ALCHEMY_CONFORMANCE_OUT"])
        ctx = c.Context(SimpleNamespace(command="build", sources=out, out=out, native=False, jobs=1,
                                        alchemy=os.environ["ALCHEMY_FX"], llvm_source=out, runtime_dir=[]))
        runtime = ctx.runtime_dirs[0]
        source = c.REPO / "src/alchemy/objc/tests/fixtures/objc_exceptions.m"
        obj = out / "obj" / "objc_exceptions.o"
        self.assertEqual(ctx.compile(source, obj, ["-I", str(c.REPO / "runtime/include"), "-fobjc-exceptions",
                                                   "-fexceptions", "-fno-stack-protector", "-fno-builtin"]), "")
        for mode, flags in (("implicit", []), ("explicit", [f"-L{runtime}", str(runtime / "libc++abi.dylib"),
                                                            str(runtime / "libunwind.dylib")])):
            with self.subTest(mode=mode):
                guest = c.Test(f"alchemy/objc_exceptions_{mode}", out / "obj" / f"objc_exceptions_{mode}")
                self.assertEqual(ctx.link([obj], guest.exe, libs=("objc",), flags=flags), "")
                result = ctx.run_test(guest)
                self.assertEqual(result.status, "PASS", result.output)
                self.assertEqual(result.output.strip(), "Objective-C exceptions: 1111 3")


if __name__ == "__main__":
    unittest.main()
