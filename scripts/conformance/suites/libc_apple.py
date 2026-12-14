"""Apple Libc's own unit tests (Libc-1752.120.2 tests/, APSL-2.0) on the darwintest harness."""
import re
import shutil

import _darwintest as dt
import conformance as c

# tests/Makefile EXCLUDED_SOURCES
EXCLUDED = {"locale": "excluded upstream", "os_boot_mode": "excluded upstream", "qsort_perf": "excluded upstream"}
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
    have_apfs = (ctx.sysroot / "usr/include/apfs/apfs_fsctl.h").is_file()
    tests = dt.build_suite(ctx, "libc_apple", libc / "tests", owner, excluded=EXCLUDED,
                          extra_includes=[libc / "darwin"],
                          # Upstream relies on transitive includes for these
                          # declarations. Keep implicit-function errors enabled.
                          file_flags={
                              "abort_tests": ["-fstack-check"],  # Libc tests/Makefile
                              "backtrace": stack_flags,
                              "darwin_bsd": ["-include", str(c.HERE / "shims" / "libdarwin" / "bsd_internal.h")],
                              "dirstat": [] if have_apfs else ["-idirafter", str(c.HERE / "shims" / "dirstat")],
                              "thread_stack_pcs": stack_flags,
                              "execvp": ["-include", "fcntl.h", "-include", "sys/stat.h", "-include", "spawn.h"],
                              "fflush": ["-include", str(c.HERE / "shims" / "fflush_no_hdiutil.h")],
                              "fts_fd_leak": ["-include", "sys/stat.h"],
                              "fts_simple": ["-include", "sys/param.h"],
                              # Omit Libc's experimental libtrace flag. XNU's os/log_private.h
                              # lacks the userspace log pack API. The standard os/assumes.h
                              # path preserves variant.c's one-argument crashes and assertions.
                              "os_variant": ["-iquote", str(libc / "tests"),
                                             "-include", str(c.HERE / "shims" / "libdarwin" / "variant_internal.h")],
                              "realpath_edge": ["-iquote", str(libc / "fbsdcompat")],
                              "subsystem_test": ["-include", "limits.h", "-include", "sys/stat.h"],
                          })
    # Keep one explicit skip in every manifest. Successful preprocessing
    # drops this guarded case, while a failed build reports all raw T_DECLs.
    dmg = "libc_apple/fflush/fclose_enospc"
    tests = [test for test in tests if test.name != dmg]
    tests.append(c.Test(name=dmg, exe=ctx.out / "libc_apple" / "bin" / "fflush", args=["fclose_enospc"],
                        cwd=ctx.out / "libc_apple" / "run" / "fflush",
                        skip="requires hdiutil to create, mount and fill a disk image"))
    # Darwin tests look up data relative to the installed test directory.
    # Keep those inputs with their individual run directories when the test
    # tree moves to the Apple Silicon runner.
    for stem, asset in (("ftell_ungetc", "assets/ftell_ungetc.txt"),
                        ("collate", "locales/legacy.subst/LC_COLLATE")):
        destination = ctx.out / "libc_apple" / "run" / stem / asset
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(libc / "tests" / asset, destination)
    # This binary has its own main, so the T_DECL driver does not build it.
    # The parent spawns ./subsystem_test_helper relative to its working
    # directory, which travels with the test tree to the native macOS job.
    for test in tests:
        # This upstream case checks Pacific transitions in 2003. Set only
        # this program's environment on both native and translated hosts.
        if test.name == "libc_apple/stdtime/strptime_asctime":
            test.env["TZ"] = "America/Los_Angeles"
        if not have_apfs and test.name == "libc_apple/dirstat/dirstat_flags" and not test.build_error:
            test.build_error = "dirstat_flags requires the private apfs/apfs_fsctl.h for APFS directory counters"
        if test.exe.stem == "subsystem_test" and not test.skip and not test.build_error:
            obj = ctx.out / "libc_apple" / "obj" / "subsystem_test_helper.o"
            test.build_error = ctx.compile(libc / "tests" / "subsystem_test_helper.c", obj,
                                           [*dt.FLAGS, "-I", str(libc / "darwin")]) or \
                ctx.link([obj], test.cwd / "subsystem_test_helper")
    return tests


classify = dt.classify
