"""Run unmodified macOS command-line tools under Alchemy or Darling.

Use the same universal executables and header tree for both runs. The comparison
checks those inputs and only compares timings for verified, matching outputs.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import zipfile


def digest(data):
    return hashlib.sha256(data).hexdigest()


def prepare(work, headers):
    files = {}
    for path in sorted(headers.rglob("*.h"), key=lambda p: p.relative_to(headers).as_posix()):
        name = path.relative_to(headers).as_posix()
        if not all(c.isalnum() or c in "_-./+" for c in name):
            raise ValueError(f"Unsupported fixture name {name!r}")
        data = path.read_bytes()
        dest = work / "include" / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)
        files[f"include/{name}"] = digest(data)
    if not files:
        raise ValueError("No SDK headers found")
    rules = ["rule hash", "  command = cmake -E sha256sum $in"]
    tests = []
    for i, name in enumerate(files):
        rules.append(f"build h{i}: hash {name}")
        tests.append(f'add_test("{name}" "cmake" "-E" "sha256sum" "{name}")')
    rules.append("build headers: phony " + " ".join(f"h{i}" for i in range(len(files))))
    (work / "build.ninja").write_bytes(("\n".join(rules) + "\n").encode())
    (work / "CTestTestfile.cmake").write_bytes(("\n".join(tests) + "\n").encode())
    (work / "CPackConfig.cmake").write_bytes(b"""set(CPACK_PACKAGE_NAME "headers")
set(CPACK_PACKAGE_VERSION "1.0")
set(CPACK_PACKAGE_FILE_NAME "headers")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Alchemy public headers")
set(CPACK_PACKAGE_DESCRIPTION "Alchemy public headers")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
set(CPACK_INSTALLED_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/include;/include")
""")
    return files


def verify(name, stdout, work, files):
    lines = stdout.decode("utf-8").splitlines()
    if name == "ninja":
        if lines != [f"cmake -E sha256sum {path}" for path in files]:
            raise ValueError("Ninja command list differs")
    elif name == "cmake":
        if lines != [f"{value}  {path}" for path, value in files.items()]:
            raise ValueError("CMake SHA-256 list differs")
    elif name == "ctest":
        tests = json.loads(stdout)["tests"]
        if [test["name"] for test in tests] != list(files):
            raise ValueError("CTest discovery differs")
    elif name == "cpack":
        with zipfile.ZipFile(work / "headers.zip") as archive:
            entries = [item for item in archive.infolist() if not item.is_dir()]
            if len(entries) != len(files) or any(
                item.filename not in files or item.file_size != (work / item.filename).stat().st_size
                or digest(archive.read(item)) != files[item.filename] for item in entries
            ) or {item.filename for item in entries} != set(files):
                raise ValueError("CPack archive contents differ")


def timed_run(command, work, env, out, err, timeout):
    # wait(timeout) on some POSIX Python versions polls with up to 50 ms
    # between polls. Keep the timeout off the path that timestamps exit.
    expired = threading.Event()
    start = time.perf_counter_ns()
    with subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                          stdout=out, stderr=err, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as proc:
        def terminate():
            expired.set()
            proc.kill()

        timer = threading.Timer(timeout, terminate)
        timer.start()
        try:
            status = proc.wait()
            elapsed = (time.perf_counter_ns() - start) / 1e6
        finally:
            timer.cancel()
            timer.join()
        if expired.is_set():
            raise subprocess.TimeoutExpired(command, timeout)
        if status:
            raise ValueError(f"exit {status}")
    return elapsed


def measure(args, work, files, name, options):
    binary = (args.ninja if name == "ninja" else args.cmake_bin / name).resolve(strict=True)
    result = {"sha256": digest(binary.read_bytes()), "ms": [], "passed": False}
    if args.alchemy:
        command = [str(args.alchemy.resolve()), "--runtime-dir", str(args.runtime.resolve()), str(binary)]
    else:
        command = [str(args.darling.resolve()), "shell", "/Volumes/SystemRoot" + str(binary)]
    env = dict(os.environ, ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1", ALCHEMY_NETWORK="loopback")
    env.pop("ALCHEMY_PROBE_MISSING", None)
    for iteration in range(args.runs + 1):
        if name == "cpack":
            (work / "headers.zip").unlink(missing_ok=True)
        # A first Darling invocation can start a persistent server that inherits
        # file descriptors. File-backed output avoids waiting for its pipe EOF.
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            try:
                elapsed = timed_run([*command, *options], work, env, out, err, args.timeout)
                out.seek(0)
                verify(name, out.read(), work, files)
            except (subprocess.TimeoutExpired, ValueError, OSError, KeyError, zipfile.BadZipFile) as error:
                err.seek(max(0, err.seek(0, os.SEEK_END) - 1024))
                out.seek(max(0, out.seek(0, os.SEEK_END) - 1024))
                result["error"] = str(error)
                result["diagnostic"] = (err.read(1024) + out.read(1024)).decode("utf-8", "replace")
                return result
        if iteration:
            result["ms"].append(round(elapsed, 3))
        else:
            result["warmup_ms"] = round(elapsed, 3)
    result.update(passed=True, median_ms=round(statistics.median(result["ms"]), 3))
    return result


def run(args):
    if args.alchemy and not args.runtime:
        raise ValueError("--alchemy requires --runtime")
    if args.runs < 1 or args.timeout <= 0:
        raise ValueError("--runs and --timeout must be positive")
    with tempfile.TemporaryDirectory(prefix="toolbench-", dir=Path.cwd()) as temp:
        work = Path(temp)
        files = prepare(work, args.headers)
        cases = {"ninja": ["-t", "commands", "headers"], "cmake": ["-E", "sha256sum", *files],
                 "ctest": ["--show-only=json-v1"], "cpack": ["-G", "ZIP", "--config", "CPackConfig.cmake"]}
        fixtures = {path.name: digest(path.read_bytes()) for path in work.iterdir() if path.is_file()}
        report = {"engine": "alchemy" if args.alchemy else "darling", "headers": len(files),
                  "inputs": digest(json.dumps([files, fixtures, cases], sort_keys=True).encode()), "cases": {}}
        for name, options in cases.items():
            result = measure(args, work, files, name, options)
            report["cases"][name] = result
            print(name, result.get("median_ms", result.get("error")), flush=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return int(any(not item["passed"] for item in report["cases"].values()))


def compare(paths):
    reports = [json.loads(path.read_text(encoding="utf-8")) for path in paths]
    a, b = sorted(reports, key=lambda report: report["engine"])
    if (a["engine"], b["engine"]) != ("alchemy", "darling") or a["inputs"] != b["inputs"]:
        raise ValueError("Expected one report per engine with matching inputs")
    if a["cases"].keys() != b["cases"].keys() or any(
        entry["sha256"] != b["cases"][name]["sha256"] for name, entry in a["cases"].items()
    ):
        raise ValueError("Tool binaries differ")
    failed = False
    print("Tool     Alchemy ms    Darling ms")
    for name in a["cases"]:
        items = [r["cases"][name] for r in (a, b)]
        failed |= any(not item["passed"] for item in items)
        values = [f'{item["median_ms"]:.1f}' if item["passed"] else "failed" for item in items]
        print(f"{name:6s} {values[0]:>12s} {values[1]:>13s}")
    return int(failed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("compare").add_argument("reports", type=Path, nargs=2)
    bench = commands.add_parser("run")
    engine = bench.add_mutually_exclusive_group(required=True)
    engine.add_argument("--alchemy", type=Path)
    engine.add_argument("--darling", type=Path)
    bench.add_argument("--runtime", type=Path)
    for option in ("ninja", "cmake-bin", "headers", "out"):
        bench.add_argument("--" + option, type=Path, required=True)
    bench.add_argument("--runs", type=int, default=3)
    bench.add_argument("--timeout", type=int, default=60)
    args = parser.parse_args()
    return run(args) if args.action == "run" else compare(args.reports)


if __name__ == "__main__":
    sys.exit(main())
