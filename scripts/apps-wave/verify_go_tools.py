"""Exercise a supplied macOS ARM64 Go distribution offline under Alchemy."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def guest_path(path):
    name = path.as_posix()
    if re.match(r"^[A-Za-z]:/", name):
        return "/Volumes/" + name[0].upper() + name[2:]
    return name


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def verify(engine, goroot, directory):
    go = goroot / "bin/go"
    gofmt = goroot / "bin/gofmt"
    compiler = goroot / "pkg/tool/darwin_arm64/compile"
    for binary in (go, gofmt, compiler):
        check(binary.is_file(), f"Missing Mac tool {binary}")

    # Go ignores go.mod at the root of the system temp directory.
    work = directory / "Example Module"
    tmp = directory / "tmp"
    home = directory / "home"
    for folder in (work, tmp, home):
        folder.mkdir()
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("GO", "ALCHEMY_", "CGO_"))}
    env.update(HOME=str(home), USERPROFILE=str(home), TMPDIR=str(tmp), TMP=str(tmp), TEMP=str(tmp),
               GOROOT=guest_path(goroot), GOPATH=guest_path(home / "go"), GOCACHE=guest_path(home / "cache"),
               GOPROXY="off", GOSUMDB="off", GOENV="off", GOWORK="off", GOTOOLCHAIN="local",
               GOTELEMETRY="off", CGO_ENABLED="0", GOFLAGS="-p=1", GOMAXPROCS="2",
               ALCHEMY_NETWORK="loopback", ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1")

    def run(tool, *args, source=b"", expected=0, trace=False):
        settings = env.copy()
        if trace:
            settings["ALCHEMY_TRACE_CALLS"] = "_fork,_execve,_wait4"
        result = subprocess.run([engine, "--no-auto-runtime", tool, *args], env=settings, cwd=work,
                                capture_output=True, input=source, timeout=90,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        log = result.stdout + result.stderr
        if result.returncode != expected or b"fork emulation:" in log:
            raise RuntimeError(f"{tool.name} {args} returned {result.returncode}, expected {expected}\n"
                               + log[:2000].decode(errors="replace"))
        if trace:
            # A failed fork can fall back to exec in the caller, producing a
            # valid object while losing the parent. Check the actual child.
            pid = re.search(rb"_fork -> (0x[0-9a-f]+)\b", result.stderr)
            check(pid and 0 < int(pid[1], 16) < 2**31 and b"_execve(" in result.stderr
                  and re.search(rb"_wait4 -> " + pid[1] + rb"\b", result.stderr),
                  f"Compiler was not reaped by the Go driver: {result.stderr[:1200]!r}")
        return result.stdout.replace(b"\r\n", b"\n"), result.stderr

    version, _ = run(go, "version")
    check(version.startswith(b"go version ") and version.strip().endswith(b" darwin/arm64"), repr(version))
    print(version.decode().strip())
    source, _ = run(gofmt, source=b"package mathdemo\nfunc Add(a,b int)int{return a+b}\n")
    check(source == b"package mathdemo\n\nfunc Add(a, b int) int { return a + b }\n", repr(source))
    (work / "add.go").write_bytes(source)
    (work / "go.mod").write_bytes(b"module example.org/mathdemo\n\ngo 1.22\n")
    package = ("-p", "example.org/mathdemo")
    run(compiler, *package, "-o", "direct.o", "add.go")
    run(go, "tool", "compile", *package, "-o", "driver.o", "add.go", trace=True)
    direct = (work / "direct.o").read_bytes()
    check(b"go object darwin arm64 " in direct and (work / "driver.o").read_bytes() == direct,
          "Direct and driver compilations did not produce identical Darwin objects")
    print("gofmt, compiler child and direct compiler output passed")

    dep = work / "double"
    dep.mkdir()
    (dep / "double.go").write_bytes(
        b'package double\nimport "example.org/mathdemo"\nfunc Twice(n int) int { return mathdemo.Add(n,n) }\n')
    names, _ = run(go, "list", "-f", "{{.ImportPath}}", "./...")
    check(set(names.splitlines()) == {b"example.org/mathdemo", b"example.org/mathdemo/double"}, repr(names))
    run(go, "build", "-buildmode=archive", "-o", "double.a", "./double")
    archive = (work / "double.a").read_bytes()
    check(archive.startswith(b"!<arch>\n") and b"go object darwin arm64 " in archive
          and b"Twice" in archive, "Invalid package archive")
    print("Offline package discovery and dependent library build passed")

    (work / "broken.go").write_bytes(b"package mathdemo\nfunc Bad() int { return undefinedName }\n")
    out, err = run(go, "tool", "compile", *package, "-o", "broken.o", "broken.go", expected=2, trace=True)
    check(b"broken.go:2:" in out + err and b"undefined: undefinedName" in out + err
          and not (work / "broken.o").exists(), "Missing compiler diagnostic or unexpected object")
    check((work / "double.a").read_bytes() == archive, "Failed compilation changed an unrelated archive")
    print("Compiler error propagation and file preservation passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alchemy", type=Path, required=True)
    parser.add_argument("--goroot", type=Path, required=True, help="Unpacked macOS ARM64 Go distribution")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="alchemy Go ") as directory:
        verify(args.alchemy.resolve(strict=True), args.goroot.resolve(strict=True), Path(directory).resolve())


if __name__ == "__main__":
    main()
