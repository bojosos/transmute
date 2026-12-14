"""Run macOS tools under Alchemy, Darling, Scion or native Apple Silicon.

Use identical universal executables and headers. Specify --arch for controlled
comparisons. Launcher-selected universal runs are application-level results.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile


TOOLS = ("ninja", "cmake", "ctest", "cpack")
NATIVE_ARCH = Path("/usr/bin/arch")
CPU = {"arm64": (0x0100000C, 0), "x86_64": (0x01000007, 3)}
FAT = {b"\xca\xfe\xba\xbe": (">", False), b"\xca\xfe\xba\xbf": (">", True),
       b"\xbe\xba\xfe\xca": ("<", False), b"\xbf\xba\xfe\xca": ("<", True)}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def select_slice(data, arch):
    """Return the exact executable bytes, including any embedded signature."""
    def matches(cpu, subtype):
        if arch == "x86_64":
            subtype &= 0x7fffffff  # ld64 sometimes sets CPU_SUBTYPE_LIB64.
        return (cpu, subtype) == CPU[arch]

    image = memoryview(data)
    if data[:4] in FAT:
        endian, wide = FAT[data[:4]]
        entry = struct.Struct(endian + ("IIQQII" if wide else "IIIII"))
        if len(data) < 8:
            raise ValueError("Truncated universal header")
        count = struct.unpack_from(endian + "I", data, 4)[0]
        end = 8 + count * entry.size
        if not 1 <= count <= 128 or end > len(data):
            raise ValueError("Invalid universal architecture table")
        ranges = []
        selected = None
        for i in range(count):
            cpu, subtype, offset, size, align, *reserved = entry.unpack_from(data, 8 + i * entry.size)
            if (offset < end or size < 32 or offset + size > len(data) or align > 31
                    or offset % (1 << align) or any(reserved)
                    or any(offset < stop and offset + size > start for start, stop in ranges)):
                raise ValueError("Invalid universal slice layout")
            ranges.append((offset, offset + size))
            if matches(cpu, subtype):
                if selected is not None:
                    raise ValueError(f"Duplicate {arch} slices")
                selected = image[offset:offset + size]
        if selected is None:
            raise ValueError(f"No generic {arch} slice")
        image = selected
    # Do not trust the outer table when identifying the actual guest.
    if len(image) < 32:
        raise ValueError("Truncated Mach-O executable")
    magic, cpu, subtype, kind = struct.unpack_from("<IIII", image)
    if magic != 0xfeedfacf or kind != 2 or not matches(cpu, subtype):
        raise ValueError(f"Expected a generic {arch} Mach-O executable")
    return image


def prepare(work, headers, max_headers=None):
    files = {}
    paths = sorted(headers.rglob("*.h"), key=lambda p: p.relative_to(headers).as_posix())
    for path in paths[:max_headers]:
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


def stage_tool(args, stage, name):
    source = (args.ninja if name == "ninja" else args.cmake_bin / name).resolve(strict=True)
    if args.out.exists() and source.samefile(args.out):
        raise ValueError(f"--out would overwrite {source}")
    data = source.read_bytes()
    metadata = {"sha256": digest(data)}
    if not args.arch:
        return source, metadata
    try:
        image = select_slice(data, args.arch)
    except ValueError as error:
        raise ValueError(f"{source}: {error}") from error
    metadata["slice_sha256"] = digest(image)
    if args.native:
        # Native arch(1) selects from the original signed bundle in place.
        return source, metadata
    binary = stage / "bin" / name
    binary.parent.mkdir(parents=True, exist_ok=True)
    binary.write_bytes(image)
    binary.chmod(0o755)
    return binary, metadata


def stage_tools(args, stage, cases):
    names = list(cases)
    if any(name in cases for name in ("ctest", "cpack")) and "cmake" not in cases:
        names.append("cmake")  # CTest and CPack locate this sibling at launch.
    tools = {name: stage_tool(args, stage, name) for name in names}
    if args.arch and not args.native and "cmake" in names:
        share = args.cmake_bin.resolve().parent / "share"
        if share.is_dir():
            # Keep ../share/cmake-*/Modules available next to the thin tools.
            # A relative symlink also works inside Darling's SystemRoot mount.
            try:
                (stage / "share").symlink_to(os.path.relpath(share, stage), target_is_directory=True)
            except (OSError, ValueError):
                # Windows can deny symlinks or place the inputs on another drive.
                shutil.copytree(share, stage / "share", copy_function=shutil.copyfile)
    return tools


def launch_command(args, binary):
    if args.alchemy:
        command = [str(args.launcher)]
        for directory in args.runtime:
            command.extend(["--runtime-dir", str(directory.resolve())])
        return [*command, str(binary)]
    if args.darling:
        return [str(args.launcher), "shell", "/Volumes/SystemRoot" + str(binary)]
    if args.scion:
        return [str(args.launcher), str(binary)]
    return [str(args.launcher), "-arm64", str(binary)]


def measure(args, work, files, name, options, tool):
    binary, metadata = tool
    result = {**metadata, "ms": [], "passed": False}
    command = launch_command(args, binary)
    env = dict(os.environ, ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1", ALCHEMY_NETWORK="loopback")
    env.pop("ALCHEMY_PROBE_MISSING", None)
    if args.alchemy:
        # A developer's installed packs must not silently fill gaps in
        # the runtime selected for this comparison.
        env.pop("ALCHEMY_RUNTIME_DIR", None)
        env["ALCHEMY_NO_AUTO_RUNTIME"] = "1"
    if args.scion:
        # Explicit slices are already thin. Leave universal selection to
        # the launcher when the benchmark did not request an architecture.
        env.pop("SCION_ARCH", None)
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
    if args.runtime and not args.alchemy:
        raise ValueError("--runtime is only used with --alchemy")
    for path in args.runtime:
        if not path.is_dir():
            raise ValueError(f"Missing guest runtime directory: {path}")
    if "ninja" in args.cases and not args.ninja:
        raise ValueError("The ninja case requires --ninja")
    if set(args.cases) - {"ninja"} and not args.cmake_bin:
        raise ValueError("The CMake tools require --cmake-bin")
    if args.runs < 1 or args.timeout <= 0 or (args.max_headers is not None and args.max_headers < 1):
        raise ValueError("--runs, --timeout and --max-headers must be positive")
    launchers = {"alchemy": args.alchemy, "darling": args.darling, "scion": args.scion,
                 "native": NATIVE_ARCH if args.native else None}
    engine, launcher = next((name, path) for name, path in launchers.items() if path)
    machine = platform.machine().lower()
    host = {"os": platform.system(), "release": platform.release(),
            "arch": {"amd64": "x86_64", "aarch64": "arm64"}.get(machine, machine)}
    if args.native:
        if host["os"] != "Darwin" or host["arch"] != "arm64" or args.arch == "x86_64":
            raise ValueError("--native requires Apple Silicon macOS, arm64 Python and an arm64 guest")
        args.arch = "arm64"
    args.launcher = launcher.resolve(strict=True)
    if args.out.exists() and args.launcher.samefile(args.out):
        raise ValueError("--out would overwrite the launcher")
    launcher_hash = digest(args.launcher.read_bytes())
    with tempfile.TemporaryDirectory(prefix="toolbench-", dir=Path.cwd()) as temp:
        work = Path(temp)
        files = prepare(work, args.headers, args.max_headers)
        cases = {"ninja": ["-t", "commands", "headers"], "cmake": ["-E", "sha256sum", *files],
                 "ctest": ["--show-only=json-v1"], "cpack": ["-G", "ZIP", "--config", "CPackConfig.cmake"]}
        cases = {name: options for name, options in cases.items() if name in args.cases}
        fixtures = {path.name: digest(path.read_bytes()) for path in work.iterdir() if path.is_file()}
        tools = stage_tools(args, work / "tools", cases)
        report = {"engine": engine, "host": host, "guest_arch": args.arch or "launcher-default",
                  "launcher_sha256": launcher_hash, "label": args.label,
                  "runs": args.runs, "timeout_s": args.timeout, "headers": len(files),
                  "header_sha256": digest(json.dumps(files, sort_keys=True).encode()),
                  "companions": {name: meta for name, (_, meta) in tools.items() if name not in cases},
                  "inputs": digest(json.dumps([files, fixtures, cases], sort_keys=True).encode()), "cases": {}}
        if args.alchemy:
            # Preserve lookup order and hash the guest libraries outside the timed interval.
            report["runtime_dylibs"] = [
                {p.name: digest(p.read_bytes()) for p in sorted(directory.glob("*.dylib")) if p.is_file()}
                for directory in args.runtime]
        print(f'{engine} on {host["os"]}/{host["arch"]}, guest {report["guest_arch"]}, {len(files)} headers')
        for name, options in cases.items():
            result = measure(args, work, files, name, options, tools[name])
            report["cases"][name] = result
            print(name, result.get("median_ms", result.get("error")), flush=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return int(any(not item["passed"] for item in report["cases"].values()))


def compare(paths, allow_cross_isa=False):
    reports = [json.loads(path.read_text(encoding="utf-8")) for path in paths]
    a, b = sorted(reports, key=lambda report: report["engine"])
    engines = {a["engine"], b["engine"]}
    if not engines <= {"alchemy", "darling", "scion", "native"}:
        raise ValueError("Unknown benchmark engine")
    same_engine = len(engines) == 1
    if (a["inputs"] != b["inputs"] or not a["cases"] or a["cases"].keys() != b["cases"].keys()
            or a.get("companions", {}).keys() != b.get("companions", {}).keys()):
        raise ValueError("Benchmark inputs or case sets differ")
    arches = [r.get("guest_arch", "launcher-default") for r in (a, b)]
    controlled = arches[0] in CPU and arches[0] == arches[1]
    if same_engine:
        if not controlled:
            raise ValueError("Comparing builds of one engine requires the same explicit --arch")
        hashes = [r.get("launcher_sha256") for r in (a, b)]
        if any(not isinstance(h, str) or len(h) != 64 or set(h) - set("0123456789abcdef") for h in hashes):
            raise ValueError("Comparing builds requires both launcher SHA-256 hashes")
        if hashes[0] == hashes[1]:
            raise ValueError("Both reports used the same launcher binary")
        if a.get("runtime_dylibs") != b.get("runtime_dylibs"):
            raise ValueError("Guest runtime libraries or lookup order differ")
    if not controlled and not allow_cross_isa:
        raise ValueError(f"Different or unverified guest architectures ({arches[0]}, {arches[1]}). "
                         "Run both with the same --arch, or use --allow-cross-isa for an application-level comparison")
    for group in ("cases", "companions"):
        for name, left in a.get(group, {}).items():
            right = b[group][name]
            if left["sha256"] != right["sha256"]:
                raise ValueError(f"{name} input executables differ")
            if controlled and (not left.get("slice_sha256") or left["slice_sha256"] != right.get("slice_sha256")):
                raise ValueError(f"{name} selected slice hashes are missing or differ")
    failed = False
    print(f"Same guest architecture ({arches[0]})" if controlled else
          f"Application-level comparison only ({arches[0]} vs {arches[1]})")
    titles = []
    for report in (a, b):
        label = report.get("label") if a.get("label") != b.get("label") else None
        short = report["launcher_sha256"][:12] if same_engine else report["engine"]
        titles.append(((label or short) + " ms").rjust(12))
        if "host" in report:
            host = report["host"]
            build = f'{report["engine"]} {short}' if same_engine else short
            title = f"{label} ({build})" if label else build
            print(f'{title} on {host["os"]}/{host["arch"]}, guest {report["guest_arch"]}')
    print(f'{"Tool":6s} {titles[0]} {titles[1]}')
    for name in a["cases"]:
        items = [r["cases"][name] for r in (a, b)]
        failed |= any(not item["passed"] for item in items)
        values = [f'{item["median_ms"]:.1f}' if item["passed"] else "failed" for item in items]
        print(f"{name:6s} {values[0].rjust(len(titles[0]))} {values[1].rjust(len(titles[1]))}")
    return int(failed)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    comparison = commands.add_parser("compare")
    comparison.add_argument("reports", type=Path, nargs=2)
    comparison.add_argument("--allow-cross-isa", action="store_true",
                            help="compare different engines running the same apps with different or unverified slices")
    bench = commands.add_parser("run")
    engine = bench.add_mutually_exclusive_group(required=True)
    engine.add_argument("--alchemy", type=Path)
    engine.add_argument("--darling", type=Path)
    engine.add_argument("--scion", type=Path, help="path to the Scion CLI launcher")
    engine.add_argument("--native", action="store_true", help="use arch -arm64 on Apple Silicon macOS")
    bench.add_argument("--arch", choices=CPU, help="select an exact guest slice (default: leave to launcher)")
    bench.add_argument("--label", help="short build label displayed in comparisons")
    bench.add_argument("--cases", choices=TOOLS, nargs="+", default=TOOLS)
    bench.add_argument("--max-headers", type=int, help="use the first N headers in relative-path order")
    bench.add_argument("--runtime", type=Path, action="append", default=[],
                       help="explicit Alchemy guest runtime directory, repeat in lookup order")
    bench.add_argument("--ninja", type=Path)
    bench.add_argument("--cmake-bin", type=Path)
    for option in ("headers", "out"):
        bench.add_argument("--" + option, type=Path, required=True)
    bench.add_argument("--runs", type=int, default=3)
    bench.add_argument("--timeout", type=int, default=60)
    args = parser.parse_args(argv)
    try:
        return run(args) if args.action == "run" else compare(args.reports, args.allow_cross_isa)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    sys.exit(main())
