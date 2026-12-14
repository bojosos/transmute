"""Build a native ARM64 project with macOS CMake, Ninja, Clang and LLD under Alchemy."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))  # Also works under python -I.
from verify_llvm_sdk import MH_EXECUTE, ROOT, TARGET, check_image, check_sdk, guest_path


def verify(args, work):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("ALCHEMY_", "CMAKE_", "DYLD_", "CLANG_"))}
    for key in ("CC", "CXX", "CFLAGS", "CPPFLAGS", "CXXFLAGS", "LDFLAGS", "SDKROOT", "CPATH",
                "MACOSX_DEPLOYMENT_TARGET", "C_INCLUDE_PATH", "LIBRARY_PATH", "CCC_OVERRIDE_OPTIONS"):
        env.pop(key, None)
    env.update(HOME=str(work), USERPROFILE=str(work), TMP=str(work), TEMP=str(work), TMPDIR=str(work),
               CMAKE_BUILD_PARALLEL_LEVEL="1", ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1", ALCHEMY_NETWORK="loopback")
    command = [args.engine, "--no-auto-runtime", "--runtime-dir", args.runtime,
               "--runtime-dir", args.libxml2, "--runtime-dir", args.libcurl]

    def run(*argv, trace=False):
        result = subprocess.run([*command, *argv], cwd=work, stdin=subprocess.DEVNULL,
                                capture_output=True, timeout=args.timeout,
                                env=dict(env, ALCHEMY_TRACE_PROCESS="spawn") if trace else env,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0) |
                                getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
        log = (result.stdout + b"\n" + result.stderr).decode(errors="replace")
        if result.returncode or "command not found" in log:
            raise RuntimeError(f"{argv} exited {result.returncode}\n{log[-3500:]}")
        if trace:
            # Ninja can redirect child stderr to stdout. Only count actual
            # child records, never command echoes or linker flags.
            return set(re.findall(r"\[alchemy process\] child \d+ of \d+: (.*?) '", log))
        return result.stdout.replace(b"\r\n", b"\n")

    def require_tools(children, *expected):
        missing = {guest_path(path) for path in expected} - children
        if missing:
            raise ValueError(f"Missing guest child launches: {sorted(missing)}")

    cmake = args.cmake_bin / "cmake"
    clang, ar, ranlib, linker = (args.llvm_bin / name for name in ("clang", "llvm-ar", "llvm-ranlib", "ld64.lld"))
    src = work / "source tree"
    shutil.copytree(HERE / "fixtures/cmake-sdk", src)
    include = src / "value.h"
    include.write_bytes(b"#define VALUE 42\n")
    output = "build tree"
    children = run(cmake, "-S", src.name, "-B", output, "-G", "Ninja",
                   "-DCMAKE_MAKE_PROGRAM=" + guest_path(args.ninja),
                   "-DCMAKE_C_COMPILER=" + guest_path(clang), "-DCMAKE_C_COMPILER_TARGET=" + TARGET,
                   "-DCMAKE_AR=" + guest_path(ar), "-DCMAKE_RANLIB=" + guest_path(ranlib),
                   "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld", "-DCMAKE_OSX_SYSROOT=" + guest_path(args.sdk),
                   "-DCMAKE_OSX_DEPLOYMENT_TARGET=11.0", "-DCMAKE_OSX_ARCHITECTURES=arm64", trace=True)
    require_tools(children, args.ninja, clang)
    if "uname" not in children:
        raise ValueError("CMake did not discover the guest uname utility")
    print("CMake compiler discovery and configure-time execution passed", flush=True)

    app = work / output / "hello"
    build = [cmake, "--build", output, "--parallel", "1", "--verbose"]

    def check_build(value):
        require_tools(run(*build, trace=True), args.ninja, clang, ar, ranlib, linker)
        check_image(app, MH_EXECUTE)
        for options in ([], ["--load-base", "0x120000000"]):
            actual = run(*options, app, "two words")
            if actual != f"Darwin-23.0.0 arm64 {value}\n".encode():
                raise ValueError(f"Unexpected program output: {actual[:256]!r}")
        print(f"Static library and executable passed at both load addresses (VALUE={value})", flush=True)

    check_build(42)
    listing = json.loads(run(args.cmake_bin / "ctest", "--test-dir", output, "--show-only=json-v1"))
    tests = listing["tests"]
    if len(tests) != 1 or tests[0]["name"] != "sdk-hello" or tests[0]["command"] != [guest_path(app), "two words"]:
        raise ValueError(f"Unexpected CTest discovery: {tests!r}")
    children = run(*build, trace=True)
    require_tools(children, args.ninja)
    if children.intersection(guest_path(tool) for tool in (clang, ar, ranlib, linker)):
        raise ValueError("Unchanged build recompiled or relinked the program")
    print("CTest discovery and unchanged Ninja build passed", flush=True)
    include.write_bytes(b"#define VALUE 73\n")
    check_build(73)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("engine", "cmake-bin", "ninja", "llvm-bin", "sdk"):
        parser.add_argument("--" + name, type=Path, required=True)
    for name in ("runtime", "libxml2", "libcurl"):
        pack = "llvm" if name == "runtime" else name
        parser.add_argument("--" + name, type=Path, default=ROOT / f"artifacts/alchemy-{pack}-arm64")
    parser.add_argument("--timeout", type=int, default=300, help="seconds per guest launch")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    try:
        for name, value in vars(args).items():
            if isinstance(value, Path):
                setattr(args, name, value.resolve(strict=True))
        check_sdk(args.sdk)
        with tempfile.TemporaryDirectory(prefix="Alchemy CMake ") as directory:
            verify(args, Path(directory).resolve())
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
        sys.exit(f"CMake SDK verification failed: {exc}")


if __name__ == "__main__":
    main()
