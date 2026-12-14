"""Apple Libc's own unit tests (Libc-1752.120.2 tests/, APSL-2.0) on the darwintest harness."""
import re

import _darwintest as dt
import conformance as c

# tests/Makefile EXCLUDED_SOURCES, plus tests that drive tools a guest does not have.
EXCLUDED = {"locale": "excluded upstream", "os_boot_mode": "excluded upstream", "qsort_perf": "excluded upstream",
            "fflush": "drives hdiutil (disk images)"}
AREAS = [(r"printf|scanf|strto|wcs|mbs|wchar|locale|collat|ctype|rune", "stdio-locale"),
         (r"time|strftime|strptime|tz", "time"), (r"str|mem|bcopy", "string"),
         (r"qsort|psort|heap|sort", "sort"), (r"os_|assumes|crash|abort", "os"),
         (r"fts|glob|dir|path|realpath|stat|file|fopen|fflush|fmemopen|open_memstream|stdio", "files"),
         (r"exec|spawn|popen|system|fork|signal", "process-signals"), (r"net|inet|ether|addr", "network")]


def owner(name):
    return "fw-system"


def area(name):
    base = name.split("/", 1)[1]
    return next((a for pattern, a in AREAS if re.search(pattern, base)), "misc")


def build(ctx):
    libc = ctx.source("Libc")
    # execvp.c copies /usr/bin/true with fcopyfile, chmods the copies, and
    # searches for them. Supply a real arm64 executable in the isolated root.
    # The native runner uses the system's copy on macOS.
    if not ctx.native:
        (ctx.guest_root() / "bin").mkdir(exist_ok=True)
        obj = ctx.out / "guest-tools" / "true.o"
        error = ctx.compile(c.HERE / "darwintest" / "true.c", obj) or \
            ctx.link([obj], ctx.guest_root() / "usr" / "bin" / "true")
        if error:
            raise SystemExit(f"cannot build guest /usr/bin/true: {error}")
    # Libc's tests use a few Libc-internal headers (libc_private.h and friends) from the sources.
    # Only the backtrace sources need the private Swift task TSD slot.
    # Scope our declaration to those files without shadowing the other upstream
    # pthread headers used by this suite and libpthread.
    stack_flags = ["-I", str(c.HERE / "shims" / "stack")]
    return dt.build_suite(ctx, "libc_apple", libc / "tests", owner, excluded=EXCLUDED,
                          extra_includes=[libc / "darwin"],
                          # Upstream relies on transitive includes for these
                          # declarations. Keep implicit-function errors enabled.
                          file_flags={
                              "abort_tests": ["-fstack-check"],  # Libc tests/Makefile
                              "backtrace": stack_flags,
                              "darwin_bsd": ["-include", str(c.HERE / "shims" / "libdarwin" / "bsd_internal.h")],
                              "thread_stack_pcs": stack_flags,
                              "execvp": ["-include", "fcntl.h", "-include", "sys/stat.h", "-include", "spawn.h"],
                              "fts_fd_leak": ["-include", "sys/stat.h"],
                              "fts_simple": ["-include", "sys/param.h"],
                              "realpath_edge": ["-iquote", str(libc / "fbsdcompat")],
                          })


classify = dt.classify
