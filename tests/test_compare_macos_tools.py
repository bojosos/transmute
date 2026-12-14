"""Lightweight tests for the benchmark harness. No guest launchers required."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock


script = Path(__file__).resolve().parents[1] / "scripts/apps-wave/compare_macos_tools.py"
spec = importlib.util.spec_from_file_location("compare_macos_tools", script)
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)


def thin(cpu, subtype):
    return struct.pack("<8I", 0xfeedfacf, cpu, subtype, 2, 0, 0, 0, 0) + b"signature"


ARM = thin(0x0100000C, 0)
X64 = thin(0x01000007, 0x80000003)


def universal(endian=">", wide=False, arm=ARM, second=256):
    header = struct.pack(endian + "II", 0xcafebabf if wide else 0xcafebabe, 2)
    for cpu, subtype, offset, size in [(0x0100000C, 0, 128, len(arm)), (0x01000007, 3, second, len(X64))]:
        header += struct.pack(endian + ("IIQQII" if wide else "IIIII"), cpu, subtype, offset, size, 4,
                              *([0] if wide else []))
    return (header.ljust(128, b"\0") + arm).ljust(256, b"\0") + X64


class ToolComparisonTests(unittest.TestCase):
    def test_exact_slice_and_thin_validation(self):
        for endian in ("<", ">"):
            for wide in (False, True):
                image = universal(endian, wide)
                self.assertEqual(bench.select_slice(image, "arm64"), ARM)
                self.assertEqual(bench.select_slice(image, "x86_64"), X64)
        self.assertEqual(bench.select_slice(ARM, "arm64"), ARM)
        for bad in (X64, thin(0x0100000C, 2), universal(arm=X64), universal()[:16],
                    universal(second=144), universal()[:-1]):
            with self.assertRaises(ValueError):
                bench.select_slice(bad, "arm64")

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.headers = self.root / "include"
        self.headers.mkdir()
        for name in ("b.h", "a.h"):
            (self.headers / name).write_bytes(name.encode())
        self.ninja = self.root / "ninja"
        self.ninja.write_bytes(universal())
        output = mock.patch("sys.stdout", new=io.StringIO())
        output.start()
        self.addCleanup(output.stop)

    def report(self, engine, *options, image=ARM, error=False, build=None):
        launcher = self.root / engine
        launcher.write_bytes((build or engine).encode())
        output = self.root / ((build or engine) + ".json")
        command = ["run", "--" + engine]
        if engine != "native":
            command.append(str(launcher))
        if engine == "alchemy":
            command.extend(["--runtime", str(self.root)])
        command.extend(["--cases", "ninja", "--headers", str(self.headers), "--max-headers", "1",
                        "--ninja", str(self.ninja), "--out", str(output), "--runs", "2", *options])

        def fake_run(cmd, work, env, out, err, timeout):
            exe = cmd[-4]
            if engine == "native":
                self.assertEqual(cmd[:3], [str(launcher), "-arm64", str(self.ninja)])
            else:
                if engine == "alchemy":
                    packs = [command[i + 1] for i, flag in enumerate(command) if flag == "--runtime"]
                    self.assertEqual(cmd[:-4], [str(launcher), *(arg for pack in packs
                                                             for arg in ("--runtime-dir", pack))])
                    self.assertEqual(env.get("ALCHEMY_NO_AUTO_RUNTIME"), "1")
                    self.assertNotIn("ALCHEMY_RUNTIME_DIR", env)
                if engine == "scion":
                    self.assertEqual(cmd[:-3], [str(launcher), exe])
                    self.assertNotIn("SCION_ARCH", env)
                if engine == "darling":
                    self.assertTrue(exe.startswith("/Volumes/SystemRoot"))
                    exe = exe[len("/Volumes/SystemRoot"):]
                self.assertEqual(Path(exe).read_bytes(), image)
            if error:
                raise ValueError("unsupported architecture")
            out.write(b"cmake -E sha256sum include/a.h\n")
            return 1.25

        with mock.patch.object(bench, "timed_run", side_effect=fake_run) as launch, \
                mock.patch.object(bench, "NATIVE_ARCH", self.root / "native"), \
                mock.patch.dict(bench.os.environ, ALCHEMY_RUNTIME_DIR="ambient", ALCHEMY_NO_AUTO_RUNTIME="0"):
            self.assertEqual(bench.main(command), int(error))
            self.assertEqual(launch.call_count, 1 if error else 3)
        self.assertEqual(self.ninja.read_bytes(), universal())
        return output

    def test_explicit_runtime_packs_keep_load_order_and_match_across_builds(self):
        extra = self.root / "curl pack"
        extra.mkdir()
        lib = extra / "libcurl.4.dylib"
        lib.write_bytes(b"first build")
        flags = ("--arch", "arm64", "--runtime", str(extra))
        old = self.report("alchemy", *flags, build="old")
        self.assertEqual(json.loads(old.read_bytes())["runtime_dylibs"],
                         [{}, {lib.name: bench.digest(lib.read_bytes())}])
        lib.write_bytes(b"different build")
        new = self.report("alchemy", *flags, build="new")
        with self.assertRaisesRegex(ValueError, "runtime"):
            bench.compare([old, new])

    def test_scion_compares_exact_slice_and_records_failure(self):
        fx = self.report("alchemy", "--arch", "arm64")
        with mock.patch.dict(bench.os.environ, SCION_ARCH="x86_64"):
            scion = self.report("scion", "--arch", "arm64")
            self.assertEqual(json.loads(scion.read_text())["engine"], "scion")
            self.assertEqual(bench.compare([scion, fx]), 0)
            intel = self.report("scion", "--arch", "x86_64", image=X64)
            with self.assertRaisesRegex(ValueError, "guest architectures"):
                bench.compare([fx, intel])
            failed = self.report("scion", "--arch", "arm64", error=True)
            self.assertEqual(bench.compare([fx, failed]), 1)

    def test_compare_two_builds_in_argument_order(self):
        old = self.report("alchemy", "--arch", "arm64", "--label", "before", build="old")
        new = self.report("alchemy", "--arch", "arm64", "--label", "after", build="new")
        self.assertEqual(json.loads(old.read_text())["launcher_sha256"], bench.digest(b"old"))
        with contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(bench.main(["compare", str(old), str(new)]), 0)
        text = output.getvalue()
        self.assertLess(text.index("before ms"), text.index("after ms"))
        self.assertIn(bench.digest(b"new")[:12], text)

    def test_compare_builds_requires_distinct_hashes_and_same_explicit_slice(self):
        old = self.report("alchemy", "--arch", "arm64", build="old")
        other = self.report("alchemy", "--arch", "arm64", build="new")
        original = other.read_text()
        for field, value in (("launcher_sha256", None), ("launcher_sha256", bench.digest(b"old")),
                             ("guest_arch", "launcher-default"), ("guest_arch", "x86_64"), ("inputs", "different")):
            data = json.loads(original)
            data[field] = value
            other.write_text(json.dumps(data))
            with self.assertRaises(ValueError):
                bench.compare([old, other], allow_cross_isa=True)

    def test_same_arch_native_and_failed_launch(self):
        fx = self.report("alchemy", "--arch", "arm64")
        with mock.patch.object(bench.platform, "system", return_value="Darwin"), \
                mock.patch.object(bench.platform, "machine", return_value="arm64"):
            native = self.report("native")
        result = json.loads(native.read_text())
        self.assertEqual(result["host"]["arch"], "arm64")
        self.assertEqual(result["guest_arch"], "arm64")
        self.assertEqual(result["cases"]["ninja"]["slice_sha256"], bench.digest(ARM))
        self.assertEqual(bench.compare([native, fx]), 0)
        failed = self.report("darling", "--arch", "arm64", error=True)
        self.assertNotIn("median_ms", json.loads(failed.read_text())["cases"]["ninja"])
        self.assertEqual(bench.compare([failed, fx]), 1)

    def test_native_rejects_non_native_hosts(self):
        with mock.patch.object(bench.platform, "system", return_value="Linux"), \
                mock.patch.object(bench, "timed_run") as launch, \
                contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as failure:
            bench.main(["run", "--native", "--cases", "ninja", "--headers", str(self.headers),
                        "--ninja", str(self.ninja), "--out", str(self.root / "report")])
        self.assertEqual(failure.exception.code, 2)
        launch.assert_not_called()

    def test_cross_isa_requires_opt_in_and_matching_binaries(self):
        fx = self.report("alchemy", "--arch", "arm64")
        for options, image in [(("--arch", "x86_64"), X64), ((), universal())]:
            report = self.report("darling", *options, image=image)
            with self.assertRaisesRegex(ValueError, "guest architectures"):
                bench.compare([fx, report])
            self.assertEqual(bench.compare([fx, report], True), 0)
        other = self.report("darling", "--arch", "arm64")
        original = other.read_text()
        for key in ("sha256", "slice_sha256", "inputs"):
            data = json.loads(original)
            target = data if key == "inputs" else data["cases"]["ninja"]
            target[key] = "changed"
            other.write_text(json.dumps(data))
            with self.assertRaises(ValueError):
                bench.compare([fx, other], True)

    def test_timing_waits_for_exit_without_timeout_polling(self):
        with mock.patch.object(bench.subprocess, "Popen") as process, \
                mock.patch.object(bench.threading, "Timer") as timer:
            child = process.return_value.__enter__.return_value
            child.wait.return_value = 0
            bench.timed_run(["guest"], self.root, {}, None, None, 60)
            child.wait.assert_called_once_with()
            timer.return_value.cancel.assert_called_once_with()
            timer.return_value.join.assert_called_once_with()

    def test_filtered_ctest_keeps_cmake_sibling_and_resources(self):
        binary = self.root / "bin"
        binary.mkdir()
        for name in ("cmake", "ctest"):
            (binary / name).write_bytes(universal())
        share = self.root / "share"
        share.mkdir()
        (share / "module").write_bytes(b"fixture")
        args = bench.argparse.Namespace(cmake_bin=binary, out=self.root / "report", arch="arm64", native=False)
        with mock.patch.object(Path, "symlink_to", side_effect=PermissionError()):
            staged = bench.stage_tools(args, self.root / "tools", ["ctest"])
        self.assertEqual(staged["cmake"][0].read_bytes(), ARM)
        self.assertEqual((self.root / "tools/share/module").read_bytes(), b"fixture")


if __name__ == "__main__":
    unittest.main()
