"""Check an unmodified macOS SwiftFormat CLI under Alchemy using disposable files."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def verify(engine, runtimes, tool, work):
    command = [engine, "--no-auto-runtime"]
    for directory in runtimes:
        command.extend(["--runtime-dir", directory])
    command.append(tool)
    env = dict(os.environ, HOME=str(work), USERPROFILE=str(work), TMPDIR=str(work),
               TEMP=str(work), TMP=str(work), NO_COLOR="1", ALCHEMY_NETWORK="loopback",
               ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1", ALCHEMY_GUI_NO_CRASH_DIALOG="1")
    env.pop("ALCHEMY_PROBE_MISSING", None)
    env.pop("ALCHEMY_RUNTIME_DIR", None)

    def run(*args, source=b"", expected=0):
        result = subprocess.run([*command, *args], input=source, cwd=work, env=env,
                                capture_output=True, timeout=90,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if result.returncode != expected:
            message = (result.stdout + result.stderr).decode("utf-8", errors="replace")
            raise RuntimeError(f"{args} returned {result.returncode}, expected {expected}\n{message[:2000]}")
        return result.stdout.replace(b"\r\n", b"\n"), result.stderr

    version, _ = run("--version")
    if not version.strip():
        raise RuntimeError("No version from SwiftFormat")
    print("SwiftFormat", version.decode().strip())
    options = ["--cache", "ignore", "--swift-version", "5.10"]
    source = (b"import Foundation\nimport Dispatch\n\nstruct Meter{\nvar value:Int\n"
              b"func doubled()->Int{\nreturn value*2\n}\n}\n")
    expected = (b"import Dispatch\nimport Foundation\n\nstruct Meter {\n    var value: Int\n"
                b"    func doubled() -> Int {\n        value * 2\n    }\n}\n")
    formatted, _ = run("stdin", *options, source=source)
    if formatted != expected:
        raise RuntimeError(f"Unexpected default rule output {formatted!r}")
    sample = work / "Sample.swift"
    sample.write_bytes(source)
    before = sample.stat()
    run(sample.name, *options)
    if sample.read_bytes() != formatted:
        raise RuntimeError("Default file formatting differs from stdin")
    if os.name == "nt":
        # Windows Python before 3.12 exposes creation time as st_ctime.
        # Foundation Date round-trips the timestamp through a floating-point interval.
        after = sample.stat()
        created = "st_birthtime_ns" if hasattr(before, "st_birthtime_ns") else "st_ctime_ns"
        if abs(getattr(before, created) - getattr(after, created)) > 2_000:
            raise RuntimeError("Formatting changed the file creation date")
    malformed = b"let answer = (\n"
    unchanged, err = run("stdin", *options, source=malformed, expected=70)
    if unchanged != malformed or b"Unexpected end of file at 2:1" not in err:
        raise RuntimeError(f"Incorrect parse failure: {unchanged!r}, {err[:500]!r}")
    print("Default rules on stdin and a file, and parse diagnostics passed")

    # A nested source directory exercises URL traversal and config discovery.
    # The single configured rule leaves the extra spaces after 'let' alone.
    (work / ".swiftformat").write_bytes(b"--rules spaceAroundOperators\n")
    sources = work / "Sample Project"
    (sources / "Nested").mkdir(parents=True)
    files = {
        sources / "First.swift": (b"let  first=1\n", b"let  first = 1\n"),
        sources / "Nested" / "Second.swift": ('let name="caf\u00e9"\n'.encode(), 'let name = "caf\u00e9"\n'.encode()),
    }
    for path, (before, _) in files.items():
        path.write_bytes(before)
    sentinel = sources / "Notes.txt"
    sentinel.write_bytes(b"let text=0\n")

    def check_files(index):
        for path, content in files.items():
            if path.read_bytes() != content[index]:
                raise RuntimeError(f"Unexpected contents of {path.name}: {path.read_bytes()!r}")
        if sentinel.read_bytes() != b"let text=0\n":
            raise RuntimeError("Non-Swift file was modified")

    out, err = run(sources.name, "--lint", *options, expected=1)
    if b"spaceAroundOperators" not in out + err or any(p.name.encode() not in out + err for p in files):
        raise RuntimeError(f"Missing per-file lint diagnostics: {(out + err)[:1000]!r}")
    check_files(0)
    run(sources.name, *options)
    check_files(1)
    run(sources.name, "--lint", *options)
    check_files(1)
    print("Config discovery, recursive formatting and both lint outcomes passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alchemy", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, action="append", required=True)
    parser.add_argument("--swiftformat", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="alchemy-swiftformat-") as directory:
        verify(args.alchemy.resolve(strict=True), [p.resolve(strict=True) for p in args.runtime],
               args.swiftformat.resolve(strict=True), Path(directory).resolve())


if __name__ == "__main__":
    main()
