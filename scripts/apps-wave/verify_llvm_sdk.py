"""Use macOS ARM64 LLVM under Alchemy to build and run real SDK guests."""
import argparse
import json
import os
from pathlib import Path
import posixpath
import re
import struct
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))  # Also works under python -I.
from compare_macos_tools import digest

TARGET = "arm64-apple-macos11"
MH_OBJECT, MH_EXECUTE = 1, 2


def guest_path(path):
    """Translate absolute host paths like alchemy::guest_path_string."""
    name = path.as_posix()
    if re.match(r"^[A-Za-z]:/", name):
        return "/Volumes/" + name[0].upper() + name[2:]
    return name


def check_sdk(sdk):
    manifest = json.loads((sdk / "manifest.json").read_bytes())
    if not isinstance(manifest, dict) or manifest.get("target") != TARGET or manifest.get("runtime") != "Alchemy":
        raise ValueError(f"{sdk} is not a staged ARM64 Alchemy SDK")
    files = {path.relative_to(sdk).as_posix(): digest(path.read_bytes())
             for path in sdk.rglob("*") if path.is_file() and path != sdk / "manifest.json"}
    if files != manifest.get("sha256") or "usr/lib/libSystem.tbd" not in files:
        raise ValueError(f"Missing or modified SDK files in {sdk}")


def check_image(path, kind):
    with path.open("rb") as stream:
        header = stream.read(32)
    if len(header) != 32 or struct.unpack_from("<4I", header) != (0xfeedfacf, 0x0100000c, 0, kind):
        raise ValueError(f"{path.name} is not a thin ARM64 Mach-O of type {kind}")


def check_linker(trace, linker):
    # The driver's argv may mention the linker even if the child never ran.
    for line in trace.splitlines():
        if re.match(rb"^\[alchemy process\] child \d+ of \d+: ", line):
            program = line.split(b": ", 1)[1].split(b" '", 1)[0]
            if program == linker.encode():
                return
    raise ValueError(f"No {linker} child in the Clang process trace")


def check_cocoa_inputs(sdk, trace):
    # Clang -H prefixes nested includes with dots. LLD -t prints input
    # files on separate lines, optionally appending the dylib install name
    # to each stub path as ".tbd(/System/...)".
    inputs = set()
    for line in trace.splitlines():
        path = re.sub(r"^\.+ ", "", line)
        path = re.sub(r"\.tbd\(/[^()]+\)$", ".tbd", path)
        inputs.add(posixpath.normpath(path))
    for name in ("AppKit", "Foundation"):
        for path in (f"usr/include/{name}/{name}.h",
                     f"System/Library/Frameworks/{name}.framework/{name}.tbd"):
            if f"{sdk}/{path}" not in inputs:
                raise ValueError(f"Clang/LLD did not report the staged SDK input {path}")


def verify(args, work):
    env = dict(os.environ, ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1", ALCHEMY_NETWORK="loopback")
    for key in ("ALCHEMY_PROBE_MISSING", "ALCHEMY_REGISTRATION_AUDIT", "ALCHEMY_ROOT",
                "ALCHEMY_TRACE_PROCESS", "SDKROOT", "CPATH", "OBJC_INCLUDE_PATH", "C_INCLUDE_PATH",
                "CPLUS_INCLUDE_PATH", "OBJCPLUS_INCLUDE_PATH", "LIBRARY_PATH", "CCC_OVERRIDE_OPTIONS"):
        env.pop(key, None)
    bin_dir = args.llvm_bin
    runtime = ["--runtime-dir", args.runtime, "--runtime-dir", args.libxml2]
    sdk = guest_path(args.sdk)
    flags = ["--target=" + TARGET, "-isysroot", sdk, "-O1", "-Werror"]

    def run(label, command, *, driver=False, cocoa=False, expected=None):
        options = dict(env, ALCHEMY_TRACE_PROCESS="spawn") if driver else env
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            try:
                result = subprocess.run([args.engine, *command], cwd=work, env=options,
                                        stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                                        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                                        timeout=args.timeout)
                if result.returncode:
                    raise ValueError(f"exit {result.returncode}")
                if driver:
                    err.seek(0)
                    trace = err.read()
                    check_linker(trace, guest_path(bin_dir / "ld64.lld"))
                    if cocoa:
                        out.seek(0)
                        check_cocoa_inputs(sdk, (trace + b"\n" + out.read()).decode(errors="replace"))
                if expected is not None:
                    out.seek(0)
                    output = out.read().replace(b"\r\n", b"\n")
                    if output != expected + b"\n":
                        raise ValueError(f"unexpected stdout {output[:200]!r}")
            except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
                err.seek(max(0, err.seek(0, os.SEEK_END) - 4096))
                raise RuntimeError(f"{label} failed ({exc})\n{err.read().decode(errors='replace')}") from exc
        print(f"{label} passed", flush=True)

    def execute(name, expected):
        app = work / name
        check_image(app, MH_EXECUTE)
        run(f"{name} default", [*runtime, app], expected=expected)
        run(f"{name} rebased", [*runtime, "--load-base", "0x120000000", app], expected=expected)

    # The archive is the only input containing _main. Successful execution
    # therefore also exercises LLD's archive member lookup.
    run("clang C", [*runtime, bin_dir / "clang", *flags, "-std=c11", "-c",
                    guest_path(ROOT / "tests/sdk/posix.c"), "-o", "posix.o"])
    check_image(work / "posix.o", MH_OBJECT)
    run("llvm-ar", [*runtime, bin_dir / "llvm-ar", "rcs", "libposix.a", "posix.o"])
    run("ld64.lld", [*runtime, bin_dir / "ld64.lld", "-arch", "arm64", "-platform_version", "macos",
                     "11.0", "11.0", "-syslibroot", sdk, "-e", "_main", "-fixup_chains", "libposix.a",
                     "-lSystem", "-o", "posix"])
    execute("posix", b"SDK POSIX passed")

    run("clang Objective-C driver", [*runtime, bin_dir / "clang", *flags, "-fuse-ld=lld", "-H", "-Wl,-t",
        guest_path(ROOT / "tests/fixtures/macos/sdk_customer.m"), "-framework", "AppKit",
        "-framework", "Foundation", "-lobjc", "-o", "cocoa"], driver=True, cocoa=True)
    execute("cocoa", b"Alchemy SDK passed")

    # The built runtime ships libc++.1.dylib without a libc++.dylib alias.
    run("clang++ driver", [*runtime, bin_dir / "clang++", *flags, "-fuse-ld=lld",
        guest_path(HERE / "fixtures/hello.cpp"), "-nostdlib++", "-L" + guest_path(args.runtime),
        "-lc++.1", "-lc++abi", "-lunwind", "-o", "cpp"], driver=True)
    execute("cpp", b"hello from clang++: sides=4 caught=-7")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, required=True, help="host alchemy-fx executable")
    parser.add_argument("--llvm-bin", type=Path, required=True, help="macOS ARM64 LLVM bin directory")
    parser.add_argument("--sdk", type=Path, required=True, help="output of scripts/build_alchemy_sdk.py")
    parser.add_argument("--runtime", type=Path, default=ROOT / "artifacts/alchemy-llvm-arm64")
    parser.add_argument("--libxml2", type=Path, default=ROOT / "artifacts/alchemy-libxml2-arm64")
    parser.add_argument("--timeout", type=int, default=180, help="seconds per guest launch")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    try:
        for key in ("engine", "llvm_bin", "sdk", "runtime", "libxml2"):
            setattr(args, key, getattr(args, key).resolve(strict=True))
        check_sdk(args.sdk)
        with tempfile.TemporaryDirectory(prefix="Alchemy LLVM ") as directory:
            verify(args, Path(directory))
    except (OSError, ValueError, RuntimeError) as exc:
        sys.exit(f"LLVM SDK verification failed: {exc}")
    print("Verified three guest builds at both load addresses.")


if __name__ == "__main__":
    main()
