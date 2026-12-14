"""Check macOS ARM64 rustc, LLVM linking and optional offline Cargo builds under Alchemy."""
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
from verify_llvm_sdk import MH_EXECUTE, MH_OBJECT, ROOT, check_image, check_sdk, guest_path


def verify_cargo(args, work, env, run):
    # No registry packages. Keep the Cargo cache, build script outputs,
    # products and generated lock file in the disposable project.
    project = work / "Rust Example"
    shutil.copytree(HERE / "fixtures/cargo-offline", project,
                    ignore=shutil.ignore_patterns("target", "Cargo.lock", ".cargo"))
    cargo_home = work / "cargo home"
    cargo_home.mkdir()
    rustc = guest_path(args.rustc)
    env.update(CARGO_HOME=guest_path(cargo_home), RUSTC=rustc,
               CARGO_TARGET_AARCH64_APPLE_DARWIN_LINKER=guest_path(args.llvm_bin / "clang"),
               CARGO_ENCODED_RUSTFLAGS="\x1f".join(["-C", "link-arg=-fuse-ld=lld",
                                                     "-C", "link-arg=-isysroot",
                                                     "-C", "link-arg=" + guest_path(args.sdk)]))
    target = project / "target/debug"
    app = target / "alchemy_local"

    previous_base = None

    def build(base, offset, *, fresh):
        nonlocal previous_base
        if previous_base is not None and base != previous_base:
            (project / "base.txt").write_bytes(f"{base}\n".encode())
        # rustc records env! dependencies in its dep-info. A different
        # value must invalidate both the library and its dependent binary.
        env["SDK_CARGO_OFFSET"] = str(offset)
        out, trace = run(args.cargo, "build", "--offline", "--quiet", "--jobs=1",
                         "--manifest-path", guest_path(project / "Cargo.toml"),
                         "--message-format=json", trace=True)
        records = [json.loads(line) for line in out.splitlines() if line.strip()]
        artifacts = [record for record in records if record["reason"] == "compiler-artifact"]
        # A change in base.txt reruns the script without recompiling it.
        expected = {"bin": fresh, "lib": fresh, "custom-build": previous_base is not None}
        if (sorted(record["target"]["kind"] for record in artifacts) != [[k] for k in sorted(expected)] or
                any(record["fresh"] != expected[record["target"]["kind"][0]] for record in artifacts) or
                sum(r["reason"] == "build-script-executed" for r in records) != 1 or
                not records[-1].get("success")):
            raise RuntimeError(f"Incorrect Cargo artifact or freshness report: {out[-2000:]!r}")
        children = re.findall(rb"\[alchemy process\] child \d+ of \d+: (.*?) '", trace)
        if not fresh and rustc.encode() not in children:
            raise RuntimeError(f"Cargo did not launch guest rustc: {children!r}")
        scripts = [path for path in children if path.endswith(b"/build-script-build")]
        if len(scripts) != int(base != previous_base):
            raise RuntimeError(f"Incorrect Cargo build script launches: {children!r}")
        generated = list(target.glob("build/alchemy_local-*/out/base.rs"))
        if len(generated) != 1 or generated[0].read_bytes() != f"{base}u32\n".encode():
            raise RuntimeError(f"Incorrect generated Rust source: {generated!r}")
        with (target / "libalchemy_local.rlib").open("rb") as lib:
            if lib.read(8) != b"!<arch>\n":
                raise RuntimeError("Cargo produced an invalid Rust library")
        check_image(app, MH_EXECUTE)
        for options in ([], ["--load-base", "0x120000000"]):
            output, _ = run(*options, app, "one argument")
            if output != f"alchemy_local@0.1.0: one argument {base + offset}\n".encode():
                raise RuntimeError(f"Incorrect Cargo guest output: {output!r}")
        previous_base = base

    build(35, 7, fresh=False)
    build(35, 7, fresh=True)
    build(35, 9, fresh=False)
    build(100, 9, fresh=False)
    build(100, 9, fresh=True)
    print("Offline Cargo build script, library, binary, cached builds, env! and file updates passed")


def verify(args, work):
    sdk = guest_path(args.sdk)
    clang = guest_path(args.llvm_bin / "clang")
    linker = guest_path(args.llvm_bin / "ld64.lld")
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("ALCHEMY_", "CARGO_", "RUST", "RAYON_", "DYLD_", "CLANG_"))}
    for key in ("MACOSX_DEPLOYMENT_TARGET", "LIBRARY_PATH", "CPATH", "C_INCLUDE_PATH", "CCC_OVERRIDE_OPTIONS"):
        env.pop(key, None)
    env.update(HOME=str(work), USERPROFILE=str(work), TMPDIR=str(work), TMP=str(work), TEMP=str(work),
               SDKROOT=sdk, CARGO_NET_OFFLINE="true", CARGO_BUILD_JOBS="1", RAYON_NUM_THREADS="1",
               ALCHEMY_NETWORK="loopback", ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1")
    command = [args.alchemy, "--no-auto-runtime", "--runtime-dir", args.runtime, "--runtime-dir", args.libxml2]

    def run(*argv, expected=0, trace=False):
        options = dict(env, ALCHEMY_TRACE_PROCESS="spawn") if trace else env
        result = subprocess.run([*command, *argv], cwd=work, env=options, stdin=subprocess.DEVNULL,
                                capture_output=True, timeout=180,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0) |
                                getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
        if result.returncode != expected:
            log = (result.stdout + result.stderr)[-3000:].decode(errors="replace")
            raise RuntimeError(f"{argv} returned {result.returncode}, expected {expected}\n{log}")
        return result.stdout.replace(b"\r\n", b"\n"), result.stderr

    version, _ = run(args.rustc, "--version", "--verbose")
    if not version.startswith(b"rustc ") or b"host: aarch64-apple-darwin" not in version.splitlines():
        raise RuntimeError(f"Unexpected compiler host: {version!r}")
    print(version.splitlines()[0].decode(), flush=True)
    flags = ["--edition=2021", "-C", "codegen-units=1", "-C", "opt-level=0", "-C", "debuginfo=0"]
    (work / "error.rs").write_bytes(b'#![no_std]\npub fn wrong() -> u32 { "text" }\n')
    _, diagnostic = run(args.rustc, "error.rs", *flags, "--crate-type=lib", "--emit=metadata",
                        "--error-format=short", "-o", "bad.rmeta", expected=1)
    if not re.search(rb"error.rs:2:\d+: error\[E0308\]: mismatched types", diagnostic) or (work / "bad.rmeta").exists():
        raise RuntimeError(f"Incorrect type-error handling: {diagnostic[:1000]!r}")

    # rustc copies its one codegen unit to the requested filename using
    # fcopyfile(COPYFILE_ALL). Compare the actual bytes, including truncation.
    (work / "add.rs").write_bytes(b'#![no_std]\n#[no_mangle]\n'
                                  b'pub extern "C" fn add(x: u32) -> u32 { x.wrapping_add(7) }\n')
    obj = work / "add.o"
    obj.write_bytes(b"x" * 8192)
    run(args.rustc, "add.rs", *flags, "--crate-type=lib", "--emit=obj", "-C", "save-temps=yes", "-o", obj.name)
    check_image(obj, MH_OBJECT)
    units = list(work.glob("*.rcgu.o"))
    if len(units) != 1 or units[0].read_bytes() != obj.read_bytes():
        raise RuntimeError("Rust output differs from the original codegen unit")
    print("Rust type diagnostic and object copy passed", flush=True)

    app = work / "hello"
    _, trace = run(args.rustc, guest_path(HERE / "fixtures/hello.rs"), *flags, "-C", "panic=abort",
                   "-C", "linker=" + clang, "-C", "link-arg=-fuse-ld=lld", "-C", "link-arg=-isysroot",
                   "-C", "link-arg=" + sdk, "-o", app.name, trace=True)
    # rustc includes the linker's stderr in its own diagnostics. Match the
    # actual child records, even with rustc's diagnostic prefix.
    children = re.findall(rb"\[alchemy process\] child (\d+) of (\d+): (.*?) '", trace)
    drivers = {pid for pid, _, path in children if path == clang.encode()}
    if not any(parent in drivers and path == linker.encode() for _, parent, path in children):
        raise RuntimeError(f"Missing guest Clang -> LLD chain: {children!r}")
    check_image(app, MH_EXECUTE)
    for options in ([], ["--load-base", "0x120000000"]):
        output, _ = run(*options, app, "one argument")
        if output != b"hello from rustc, threads sum=60, args=2\n":
            raise RuntimeError(f"Incorrect Rust guest output: {output!r}")
    print("Guest Clang and LLD link, thread joins and argv passed at both load addresses")
    if args.cargo:
        command.extend(["--runtime-dir", args.libcurl])
        verify_cargo(args, work, env, run)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alchemy", type=Path, required=True)
    parser.add_argument("--rustc", type=Path, required=True, help="macOS ARM64 rustc with the standard library")
    parser.add_argument("--cargo", type=Path, help="also check a macOS ARM64 cargo in offline mode")
    parser.add_argument("--llvm-bin", type=Path, required=True, help="macOS ARM64 directory containing clang and ld64.lld")
    parser.add_argument("--sdk", type=Path, required=True, help="Staged Alchemy SDK")
    parser.add_argument("--runtime", type=Path, default=ROOT / "artifacts/alchemy-llvm-arm64")
    parser.add_argument("--libxml2", type=Path, default=ROOT / "artifacts/alchemy-libxml2-arm64")
    parser.add_argument("--libcurl", type=Path, default=ROOT / "artifacts/alchemy-libcurl-arm64")
    args = parser.parse_args()
    for key, value in vars(args).items():
        if value is not None and (key != "libcurl" or args.cargo):
            setattr(args, key, value.resolve(strict=True))
    check_sdk(args.sdk)
    with tempfile.TemporaryDirectory(prefix="alchemy Rust ") as directory:
        verify(args, Path(directory).resolve())


if __name__ == "__main__":
    main()
