#!/usr/bin/env python3
"""Cross-platform builder for Alchemy's guest ARM64 libcurl.4.dylib runtime
(third_party/curl + runtime/libcurl/alchemy_rustls.c over Security.framework)."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


UPSTREAM = "https://github.com/curl/curl"
VERSION = "8.23.0"
ARCHIVE = "https://curl.se/download/curl-8.23.0.tar.gz"
ARCHIVE_SHA256 = "e3de77cfa6367083c776a26647fc9f633b538c06c3baa73d931a252ac8f72b49"
INSTALL_NAME = "/usr/lib/libcurl.4.dylib"
COMPATIBILITY_VERSION = "7.0.0"
CURRENT_VERSION = "9.0.0"

REQUIRED_EXPORTS = [
    "_curl_easy_cleanup", "_curl_easy_escape", "_curl_easy_getinfo", "_curl_easy_init",
    "_curl_easy_perform", "_curl_easy_reset", "_curl_easy_setopt", "_curl_easy_strerror",
    "_curl_formfree", "_curl_free", "_curl_global_cleanup", "_curl_global_init",
    "_curl_global_sslset", "_curl_multi_add_handle", "_curl_multi_cleanup",
    "_curl_multi_info_read", "_curl_multi_init", "_curl_multi_perform",
    "_curl_multi_remove_handle", "_curl_multi_setopt", "_curl_multi_strerror",
    "_curl_multi_timeout", "_curl_multi_wait", "_curl_slist_append",
    "_curl_slist_free_all", "_curl_version_info",
]

FRAMEWORK_IMPORTS = {
    "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation": ["_CFRelease"],
    "/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration": ["_SCDynamicStoreCopyProxies"],
}

EXPECTED_IMPORTS = [
    "___error", "___stderrp", "___stdinp", "___stdoutp", "_accept", "_arc4random", "_bind",
    "_bsearch", "_bzero", "_calloc", "_clock_gettime", "_close", "_connect", "_dlopen", "_dlsym",
    "_fclose", "_fcntl", "_fdopen", "_feof", "_ferror", "_fflush", "_fgets", "_fileno", "_fopen",
    "_fputc", "_fputs", "_fread", "_free", "_freeaddrinfo", "_fseek", "_fstat", "_ftell", "_fwrite", "_getaddrinfo",
    "_getenv", "_gethostname", "_getpeername", "_getsockname", "_getsockopt", "_gettimeofday",
    "_gmtime", "_if_nametoindex", "_lseek", "_malloc", "_memchr", "_memcmp", "_memcpy", "_memmove",
    "_memset", "_open", "_pipe", "_poll", "_pthread_cond_destroy", "_pthread_cond_init",
    "_pthread_cond_signal", "_pthread_cond_timedwait", "_pthread_cond_wait", "_pthread_create",
    "_pthread_detach", "_pthread_equal", "_pthread_join", "_pthread_mutex_destroy",
    "_pthread_mutex_init", "_pthread_mutex_lock", "_pthread_mutex_unlock", "_pthread_self",
    "_qsort", "_read", "_realloc", "_recv", "_rename", "_select", "_send", "_setsockopt", "_setvbuf",
    "_snprintf", "_socket", "_stat", "_strchr", "_strcmp", "_strcspn", "_strdup", "_strerror",
    "_strftime", "_strlen", "_strncmp", "_strpbrk", "_strrchr", "_strspn", "_strstr", "_time",
    "_unlink", "_write",
]


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_capture(cmd):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"command failed ({p.returncode}): {' '.join(cmd)}\n{p.stderr}\n{p.stdout}")
    return p.stdout


def default_clang() -> str:
    if os.name == "nt":
        vs_clang = Path("C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/Llvm/bin/clang.exe")
        if vs_clang.exists():
            return str(vs_clang)
    found = shutil.which("clang")
    if found:
        return found
    raise RuntimeError("clang not found; pass --clang")


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", default=str(repo / "third_party/curl"))
    parser.add_argument("--output", default=str(repo / "artifacts/alchemy-libcurl-arm64"))
    parser.add_argument("--clang", default=default_clang())
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()

    source = Path(args.source).resolve()
    out = Path(args.output).resolve()
    clang = Path(args.clang).resolve()
    tools = clang.parent
    exe_ext = ".exe" if os.name == "nt" else ""
    linker = tools / f"ld64.lld{exe_ext}"
    nm = tools / f"llvm-nm{exe_ext}"

    # Verify vendored curl provenance hashes
    prov_lines = (source / "PROVENANCE.md").read_text(encoding="utf-8").splitlines()
    pinned = [line for line in prov_lines if re.match(r"^[0-9a-f]{64}  \S", line)]
    if len(pinned) < 300:
        raise RuntimeError(f"third_party/curl/PROVENANCE.md lists only {len(pinned)} hashes")
    for line in pinned:
        expected_hash, name = line.split("  ", 1)
        path = source / name
        if not path.is_file():
            raise RuntimeError(f"vendored curl file missing: {name}")
        if sha256_file(path) != expected_hash:
            raise RuntimeError(f"vendored curl file differs from {VERSION}: {name}")

    # Expand CSOURCES from lib/Makefile.inc
    makefile = re.sub(r"\\\r?\n", " ", (source / "lib/Makefile.inc").read_text(encoding="utf-8"))
    variables = {}
    for m in re.finditer(r"(?m)^([A-Z_]+)\s*=\s*(.*)$", makefile):
        variables[m.group(1)] = [tok for tok in m.group(2).split() if tok]

    def expand(name: str):
        out_items = []
        for item in variables.get(name, []):
            m = re.match(r"^\$\(([A-Z_]+)\)$", item)
            if m:
                out_items.extend(expand(m.group(1)))
            else:
                out_items.append(item)
        return out_items

    files = [f for f in expand("CSOURCES") if f.endswith(".c")]
    if len(files) < 150:
        raise RuntimeError(f"lib/Makefile.inc lists only {len(files)} sources")

    objects_dir = out / "obj"
    objects_dir.mkdir(parents=True, exist_ok=True)
    sdk = repo / "runtime/include"
    config = repo / "runtime/libcurl"
    resource_include = run_capture([str(clang), "-print-resource-dir"]).strip() + "/include"

    flags = [
        "--target=arm64-apple-macos11", "-mcpu=generic", "-march=armv8-a", "-O2",
        "-fno-stack-protector", "-nostdinc",
        "-isystem", str(sdk), "-isystem", resource_include,
        "-I", str(config), "-I", str(source / "include"), "-I", str(source / "lib"),
        "-DHAVE_CONFIG_H", "-DBUILDING_LIBCURL", "-DNDEBUG", "-fvisibility=hidden",
        "-std=gnu11", "-Wall", "-Werror",
    ]

    jobs = [(source / "lib" / f, objects_dir / (re.sub(r"[/\\]", "_", f)[:-2] + ".o")) for f in files]
    jobs.append((config / "alchemy_rustls.c", objects_dir / "alchemy_rustls.o"))

    def compile_one(pair):
        src_path, obj_path = pair
        run_capture([str(clang), *flags, "-c", str(src_path), "-o", str(obj_path)])
        return obj_path

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        object_files = list(pool.map(compile_one, jobs))

    undefined = set()
    internal = set()
    for obj in object_files:
        for line in run_capture([str(nm), "-u", str(obj)]).splitlines():
            s = line.strip()
            if s:
                undefined.add(s)
        for line in run_capture([str(nm), "-g", "--defined-only", str(obj)]).splitlines():
            parts = line.split()
            if parts:
                internal.add(parts[-1])

    framework_names = {sym for syms in FRAMEWORK_IMPORTS.values() for sym in syms}
    imports = sorted(sym for sym in undefined if sym not in internal and sym != "___dso_handle" and sym not in framework_names)
    expected = sorted(EXPECTED_IMPORTS)
    if imports != expected:
        extra = sorted(set(imports) - set(expected))
        missing = sorted(set(expected) - set(imports))
        raise RuntimeError(f"curl libSystem imports changed: extra={extra} missing={missing}")

    link_dir = out / "link"
    link_dir.mkdir(parents=True, exist_ok=True)
    stubs = []
    sys_tbd = link_dir / "libSystem.B.tbd"
    sys_tbd.write_text("\n".join([
        "--- !tapi-tbd", "tbd-version: 4", "targets: [ arm64-macos ]",
        "install-name: '/usr/lib/libSystem.B.dylib'", "current-version: 1.0.0",
        "exports:", "  - targets: [ arm64-macos ]",
        f"    symbols: [ {', '.join(expected)} ]", "...",
    ]) + "\n", encoding="utf-8")
    stubs.append(str(sys_tbd))

    for identity, syms in FRAMEWORK_IMPORTS.items():
        tbd_path = link_dir / (identity.split("/")[-1] + ".tbd")
        tbd_path.write_text("\n".join([
            "--- !tapi-tbd", "tbd-version: 4", "targets: [ arm64-macos ]",
            f"install-name: '{identity}'", "current-version: 1.0.0",
            "exports:", "  - targets: [ arm64-macos ]",
            f"    symbols: [ {', '.join(syms)} ]", "...",
        ]) + "\n", encoding="utf-8")
        stubs.append(str(tbd_path))

    dylib = out / "libcurl.4.dylib"
    rsp = link_dir / "objects.rsp"
    rsp.write_text("\n".join(f'"{str(o).replace(os.sep, "/")}"' for o in object_files) + "\n", encoding="utf-8")
    run_capture([
        str(linker), "-arch", "arm64", "-platform_version", "macos", "11.0", "11.0",
        "-fixup_chains", "-dylib", "-install_name", INSTALL_NAME,
        "-compatibility_version", COMPATIBILITY_VERSION, "-current_version", CURRENT_VERSION,
        f"@{rsp}", *stubs, "-o", str(dylib),
    ])

    exports = sorted({line.split()[-1] for line in run_capture([str(nm), "-gU", str(dylib)]).splitlines() if line.strip()})
    missing_exp = [e for e in REQUIRED_EXPORTS if e not in exports]
    if missing_exp:
        raise RuntimeError(f"libcurl.4.dylib missing exports: {missing_exp}")
    private_exp = [e for e in exports if not e.startswith("_curl_")]
    if private_exp:
        raise RuntimeError(f"libcurl.4.dylib leaks private exports: {private_exp}")

    inc_out = out / "include/curl"
    inc_out.mkdir(parents=True, exist_ok=True)
    for h in (source / "include/curl").glob("*.h"):
        shutil.copy2(h, inc_out / h.name)
    shutil.copy2(source / "COPYING", out / "LICENSE.curl.txt")
    shutil.copy2(repo / "runtime/THIRD_PARTY_NOTICES.md", out / "THIRD_PARTY_NOTICES.md")

    guest_headers = sorted(p for p in sdk.rglob("*") if p.is_file())
    provenance = {
        "source": UPSTREAM,
        "source_version": VERSION,
        "source_archive": ARCHIVE,
        "source_archive_sha256": ARCHIVE_SHA256,
        "license": "curl",
        "install_name": INSTALL_NAME,
        "compatibility_version": COMPATIBILITY_VERSION,
        "current_version": CURRENT_VERSION,
        "target": "arm64-apple-macos11",
        "architecture_flags": ["-mcpu=generic", "-march=armv8-a"],
        "optimization": "-O2",
        "configuration": "HTTP, HTTPS (via Security.framework SecureTransport) and FILE; IPv6; Unix sockets; threaded resolver; no zlib, IDN, HTTP/2 or HTTP/3",
        "sources": [{"name": f"third_party/curl/lib/{f}", "sha256": sha256_file(source / "lib" / f)} for f in files] + [
            {"name": "runtime/libcurl/alchemy_rustls.c", "sha256": sha256_file(config / "alchemy_rustls.c")},
            {"name": "runtime/libcurl/rustls.h", "sha256": sha256_file(config / "rustls.h")},
        ],
        "clang_version": run_capture([str(clang), "--version"]).strip(),
        "linker_version": run_capture([str(linker), "--version"]).strip(),
        "guest_header_profile": "Alchemy-authored Darwin LP64 C/POSIX declarations; no Apple SDK payloads",
        "build_script_sha256": sha256_file(Path(__file__).resolve()),
        "configuration_header": {"name": "runtime/libcurl/curl_config.h", "sha256": sha256_file(config / "curl_config.h")},
        "guest_headers": [{"name": p.relative_to(sdk).as_posix(), "sha256": sha256_file(p)} for p in guest_headers],
        "exports": exports,
        "libsystem_imports": expected,
        "framework_imports": FRAMEWORK_IMPORTS,
        "outputs": [{"name": "libcurl.4.dylib", "sha256": sha256_file(dylib)}],
        "licenses": [{"name": n, "sha256": sha256_file(out / n)} for n in ("LICENSE.curl.txt", "THIRD_PARTY_NOTICES.md")],
    }
    (out / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf-8")
    print(f"Built {dylib} from curl {VERSION} + Alchemy SecureTransport TLS, {len(exports)} exports")
    return 0


if __name__ == "__main__":
    sys.exit(main())
