"""objc4's runtime tests (objc4-951.7 test/, APSL-2.0), driven the way upstream test.pl drives them.

Each test file may carry TEST_CONFIG (conditions), TEST_BUILD (build commands), TEST_ENV,
TEST_RUN_OUTPUT (a regex the output must match), TEST_CRASHES and TEST_DISABLED. Without
TEST_BUILD the test is compiled alone. A run passes when its output is exactly "OK: <name>"
(test.h's succeed()) or matches TEST_RUN_OUTPUT, with no "BAD:" line. The configuration is
test.pl's default for macOS arm64: MEM=arc unless the test allows only mrc
or the ARC branch of future.m or unload.m would omit every assertion.

Not supported, so SKIP: Swift tests, and TEST_BUILD recipes that use the shell (pipes, redirection)
or test.pl variables with no conformance equivalent (TESTLIB, XCRUN, SDK_PATH, ...).
"""
import importlib.util
import json
import os
import re
import shlex
import shutil
import struct
import subprocess

import conformance as c

CONFIG = {"OS": "macosx", "ARCH": "arm64", "CC": "clang", "CXX": "clang++", "SDK": "macosx", "BATS": "0",
          "GUARDMALLOC": "0", "BUILD": "1"}
EXT_LANGUAGE = {".m": "objective-c", ".mm": "objective-c++", ".c": "c", ".cpp": "c++", ".swift": "swift"}
ARC_LAYOUTS = {"ARCLayouts", "06-ARCLayoutsWithoutWeak"}
# These two test programs call fail() unconditionally in main. Unlike
# TEST_CRASHES, they die during image registration, before test.h can run.
PREMAIN_ABORTS = {"rootMissingCategoryClass", "rootMissingSuperclass"}
FOUNDATION_TESTS = ARC_LAYOUTS | {
    "04-load-image-notification", "05-load-image-notification2",
    "accessors", "foreach", "literals", "subscripting", "uniquelyref",
    "02-concurrentcat", "blocksAsImps", "cacheflush-constant", "initializeVersusWeak",
    "nonpointerisa", "nsexc", "rr-autorelease", "rr-autorelease-stacklogging",
    "rr-nsautorelease", "supported-inline-refcnt", "taggedNSPointers",
    "applescriptobjc", "nscdtors", "osVersion", "preAttachedCategories", "unexpectedBuildOutput",
}
WARNINGS = ["-W", "-Wall", "-Wno-deprecated-volatile", "-Wno-undef-prefix", "-Wno-unknown-warning-option",
            "-Wno-objc-load-method", "-Wno-objc-weak-compat", "-Wno-arc-bridge-casts-disallowed-in-nonarc",
            "-Wno-missing-field-initializers", "-Qunused-arguments", "-fno-caret-diagnostics"]
AREAS = [(r"weak|arr-", "weak-arc"), (r"rr|autorelease|retain|release|bigrc|pool", "refcount"),
         (r"load|unload|image|duplicate|future|ivarSlide|weakimport|weakframework", "images"),
         (r"msgSend|forward|cache|resolve|super|methodArgs|exchangeImp|addMethod", "messaging"),
         (r"synchron|sync", "sync"), (r"tagged", "tagged-pointers"), (r"exc|unwind|AltHandler", "exceptions"),
         (r"associat", "associated-objects"), (r"initialize|fork", "initialize-fork")]
UNSUPPORTED_VARS = re.compile(r"\$C\{(TESTLIB|XCRUN|SDK_PATH|FORCE_LOAD_ARCLITE|TESTINCLUDEDIR|TESTLOCALINCLUDEDIR|ARCH)\}|\$VERBOSE")


def owner(name):
    return "fw-system"


def area(name):
    base = name.split("/", 1)[1]
    return next((a for pattern, a in AREAS if re.search(pattern, base, re.I)), "metadata")


def multiline(key, text):
    """test.pl extract_multiple_multiline: KEY on its own line, then lines up to END."""
    blocks = re.findall(rf"(?ms)^[ \t]*{key}[ \t]*\n(.*?)^[ \t]*END[ \t]*$", text)
    if key == "TEST_RUN_OUTPUT":
        # Indentation and empty lines are part of the output regex. Only
        # the newline separating the last line from END is structural.
        return [b.removesuffix("\n") for b in blocks]
    return ["\n".join(line.strip() for line in b.strip("\n").splitlines()) for b in blocks]


def conditions(text, language):
    m = re.search(r"\bTEST_CONFIG\b(.*)$", text, re.M)
    conds = {"MEM": ["arc"]}
    if m:
        for item in m.group(1).split():
            if "=" in item:
                k, v = item.split("=", 1)
                conds[k] = v.split(",")
    conds.setdefault("LANGUAGE", [language])
    return conds


def allowed(values, value):
    values = [{"objc": "objective-c", "objc++": "objective-c++", "!objc": "!objective-c",
               "!objc++": "!objective-c++"}.get(v, v) for v in values]
    positive = [v for v in values if not v.startswith("!")]
    negative = [v[1:] for v in values if v.startswith("!")]
    return value not in negative and (not positive or value in positive)


def macho_reader():
    # Use the same Mach-O reader as the app inventory, including its classic
    # and chained fixup decoding. The driver runs with python -I.
    spec = importlib.util.spec_from_file_location("alchemy_objc_gap_scan", c.HERE.parent / "alchemy_objc_gap_scan.py")
    scan = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(scan)
    return scan


def verify_future_layout(executable, helper):
    """Require the MRC program and a real, patchable classref to the helper's own Sub1."""
    scan = macho_reader()
    try:
        main = scan.MachO(executable.read_bytes())
        if main.filetype != 2 or not any(name == "_objc_getFutureClass" for name, _, _ in main.symbols()[0]):
            return "future.exe does not import objc_getFutureClass (MRC branch required)"
        image = scan.MachO(helper.read_bytes())
        if image.filetype != 6:
            return f"{helper.name} is not a Mach-O dylib"

        def targets(name):
            pointers = set()
            for section in image.section(name):
                if section["size"] % 8 or section["offset"] + section["size"] > len(image.d):
                    raise ValueError(f"invalid {name} section")
                for offset in range(0, section["size"], 8):
                    pointers.add(image.ptr(section["addr"] + offset))
            return pointers

        shared = targets("__objc_classrefs") & targets("__objc_classlist")
        if not any(scan.class_name_of(image, target) == ("Sub1", "local") for target in shared):
            return f"{helper.name} has no __objc_classrefs slot pointing to its own Sub1 class"
    except (OSError, ValueError, IndexError, struct.error) as error:
        return f"cannot verify future Mach-O layout: {error}"
    return ""


def verify_unload_layout(directory):
    """Require the real unload loop and the distinct fixtures it loads or links against."""
    scan = macho_reader()

    def image(name, filetype):
        result = scan.MachO((directory / name).read_bytes())
        if result.filetype != filetype:
            raise ValueError(f"{name} has Mach-O file type {result.filetype}, expected {filetype}")
        return result

    try:
        main = image("unload.exe", 2)
        imports = {name for name, _, _ in main.symbols()[0]}
        if not {"_dlopen", "_dlclose", "_objc_copyImageNames"}.issubset(imports):
            return "unload.exe lacks the bundle load and unload checks (MRC branch required)"
        bundle = image("unload2.bundle", 8)
        if not bundle.section("__objc_classlist") or not bundle.section("__objc_protolist"):
            return "unload2.bundle lacks its Objective-C classes or protocol"
        if not image("unload3.dylib", 6).section("__objc_imageinfo"):
            return "unload3.dylib lacks __objc_imageinfo"
        if not image("unload4.dylib", 6).section("__objc_foo"):
            return "unload4.dylib lacks __objc_foo"
        # The link-time helper supplies the weak superclass. Its install
        # name deliberately resolves to a different library at run time.
        helper = image("libunload5.dylib", 6)
        missing = "_OBJC_CLASS_$_ClassThatIsWeakImportAndMissing"
        if helper.install_name != "/usr/lib/libz.1.dylib" or missing not in helper.symbols()[1]:
            return "libunload5.dylib lacks its expected install name or superclass"
        if (missing, helper.install_name, True) not in bundle.symbols()[0]:
            return "unload2.bundle lacks the weak superclass import from libunload5.dylib"
    except (OSError, ValueError, IndexError, struct.error) as error:
        return f"cannot verify unload Mach-O layout: {error}"
    return ""


def build(ctx):
    upstream = ctx.source("objc4")
    out = ctx.out / "objc4"
    if out.exists():
        shutil.rmtree(out)
    shutil.copytree(upstream / "test", out / "test")
    shutil.copytree(upstream / "runtime", out / "runtime")  # test.h includes ../runtime/isa.h
    inc = out / "inc" / "objc"
    inc.mkdir(parents=True)
    for h in (upstream / "runtime").glob("*.h"):
        shutil.copyfile(h, inc / h.name)  # objc4's private headers (objc-internal.h, objc-abi.h)
    legacy_list = upstream / "runtime" / "OldClasses.subproj" / "List.h"
    if legacy_list.is_file():
        shutil.copyfile(legacy_list, inc / legacy_list.name)
    # The tests use objc's pointer-authentication qualifiers, which a newer <ptrauth.h> than xnu's
    # defines. arm64 (not arm64e) has no pointer authentication, so they are empty.
    (out / "inc" / "ptrauth.h").write_text(
        "#include_next <ptrauth.h>\n" + "".join(
            f"#ifndef {m}\n#define {m}\n#endif\n" for m in (
                "__ptrauth_objc_isa_pointer", "__ptrauth_objc_super_pointer", "__ptrauth_objc_class_ro",
                "__ptrauth_objc_method_list_imp", "__ptrauth_objc_method_list_pointer")))
    testdir = out / "test"
    # Recipes name /dev/null as an empty input (rawisa's -sectcreate); a Windows linker would open
    # \dev\null on the current drive instead.
    empty = out / "empty"
    empty.write_bytes(b"")

    def host_path(arg):
        return str(empty) if arg == "/dev/null" else arg

    def compiler(name, language, mem, link=True):
        cxx = language in ("objective-c++", "c++")
        cmd = [str(ctx.clangxx if cxx else ctx.clang), *ctx.cflags(cxx=cxx), "-I", str(out / "inc"),
               "-I", str(testdir), *WARNINGS, "-Os", "-fuse-ld=lld", "-Wl,-undefined,dynamic_lookup",
               # succeed() prints basename(__FILE__); a Windows path has no '/' for the guest to split.
               f"-fmacro-prefix-map={testdir}{os.sep}=", f"-fmacro-prefix-map={testdir.as_posix()}/="]
        cmd[cmd.index("-O1")] = "-Os"
        cmd += {"c": ["-x", "c", "-std=gnu17"], "c++": ["-x", "c++", "-std=gnu++20"],
                "objective-c": ["-x", "objective-c", "-std=gnu17"],
                "objective-c++": ["-x", "objective-c++", "-std=gnu++20"]}[language]
        if language.startswith("objective"):
            cmd += ["-fobjc-arc"] if mem == "arc" else []
            if name in FOUNDATION_TESTS:
                cmd += ["-I", str(c.HERE / "shims" / "objc4_arc")]
        if link:
            # Libraries go before -x, which would otherwise make them source files.
            libs = ["-lobjc"] if language.startswith("objective") else []
            if cxx:
                # The shared sysroot supplies the public libc++ interface.
                # Avoid clang++ adding a second implicit -lc++ lookup.
                libs += ["-nostdlib++", *ctx.cxx_link_flags()]
            i = cmd.index("-x")
            cmd[i:i] = libs
        else:
            cmd += ["-c"]
        return [a for a in cmd if a != "-std=c++17"]

    def one(path):
        name = path.stem
        text = path.read_text(errors="replace")
        language = EXT_LANGUAGE[path.suffix]
        test = c.Test(name=f"objc4/{name}", exe=out / "build" / name / f"{name}.exe", timeout=120,
                      cwd=out / "build" / name)
        disabled = re.search(r"\bTEST_DISABLED\b(.*)$", text, re.M)
        if disabled:
            return test, "SKIP", f"TEST_DISABLED{disabled.group(1)}"
        conds = conditions(text, language)
        for key, values in conds.items():
            if key == "RUN" and values == ["0"]:
                return test, "SKIP", "RUN=0 (build-only test)"
            if key == "MEM":
                continue
            value = CONFIG.get(key, language if key == "LANGUAGE" else None)
            if value is not None and not allowed(values, value):
                return test, "SKIP", f"TEST_CONFIG {key}={','.join(values)}"
        if language == "swift":
            return test, "SKIP", "Swift test"
        # Both ARC mains just warn and exit successfully. Compile each
        # whole recipe under manual reference counting to exercise the API.
        future = path.name == "future.m"
        unload = path.name == "unload.m"
        mem = "arc" if not (future or unload) and allowed(conds["MEM"], "arc") else "mrc"
        env = {}
        m = re.search(r"\bTEST_ENV\b(.*)$", text, re.M)
        if m:
            env = dict(kv.split("=", 1) for kv in m.group(1).split() if "=" in kv)
        test.env = env
        builddir = test.cwd
        builddir.mkdir(parents=True, exist_ok=True)
        recipe = multiline("TEST_BUILD", text)
        if recipe:
            script = recipe[0]
            if unload:
                # test.pl still requests Apple's legacy archive on arm64.
                # Our macOS 11 MRC bundle needs no ARC compatibility library.
                # Only consume the token on the pinned helper link command.
                bundle_link = "$C{COMPILE} $DIR/unload2.m -o unload2.bundle -bundle $C{FORCE_LOAD_ARCLITE} -L. -lunload5"
                script = "\n".join(line.replace("$C{FORCE_LOAD_ARCLITE}", "") if line.split() == bundle_link.split()
                                   else line for line in script.splitlines())
            if UNSUPPORTED_VARS.search(script) or re.search(r"[|;>`]|&&", script.replace("2>&1", "")):
                return test, "SKIP", "TEST_BUILD recipe needs the shell or test.pl internals"
            commands = []
            source_dir = str(testdir).replace("\\", "/")
            if future or unload:
                source_dir = shlex.quote(source_dir)  # these recipes use unquoted $DIR/input.m
            for line in script.splitlines():
                line = line.strip()
                # OBJDIR is the already created working directory. Windows
                # does not have a standalone mkdir command.
                if not line or line == "mkdir -p $T{OBJDIR}":
                    continue
                line = line.replace("\\\\", "\\").replace("$DIR", source_dir)
                line = line.replace("$T{DYLIBDIR}", "@loader_path").replace("$T{OBJDIR}", ".")
                for var, lang, link in (("COMPILE_NOLINK_NOMEM", language, False), ("COMPILE_NOLINK", language, False),
                                        ("COMPILE_C", "c", True), ("COMPILE_CXX", "c++", True),
                                        ("COMPILE_MM", "objective-c++", True), ("COMPILE_M", "objective-c", True),
                                        ("COMPILE", language, True)):
                    line = line.replace(f"$C{{{var}}}", f"@@{var}@@")
                args = []
                for tok in shlex.split(line, posix=True):
                    m = re.fullmatch(r"@@(\w+)@@", tok)
                    if m:
                        var = m.group(1)
                        lang = {"COMPILE_C": "c", "COMPILE_CXX": "c++", "COMPILE_MM": "objective-c++",
                                "COMPILE_M": "objective-c"}.get(var, language)
                        args += compiler(name, lang, "mrc" if var.endswith("NOMEM") else mem, link="NOLINK" not in var)
                    elif name in ARC_LAYOUTS and tok.startswith("-DNAME="):
                        # test.pl removes the extra quotation layer around
                        # the filename. Clang needs a C string in argv.
                        args.append(tok.replace(r'\"', '"'))
                    else:
                        args.append(host_path(tok))
                # -ld_classic selects Apple's old linker to avoid ld-prime
                # folding away the classref. Keep the driver's ld64.lld and
                # require the resulting slot below, regardless of fixup format.
                if future and "-dynamiclib" in args and "-o" in args and "-ld_classic" in args and \
                        args[args.index("-o") + 1] == "future2.dylib":
                    args.remove("-ld_classic")
                commands.append(args)
        else:
            m = re.search(r"\bTEST_CFLAGS\b(.*)$", text, re.M)
            cflags = [host_path(a) for a in shlex.split(m.group(1))] if m else []
            commands = [compiler(name, language, mem) + cflags + [str(path), "-o", f"{name}.exe"]]
        for cmd in commands:
            err = run_in(cmd, builddir)
            if err:
                test.build_error = err
                break
        if future and not test.build_error:
            test.build_error = verify_future_layout(test.exe, builddir / "future2.dylib")
        if unload and not test.build_error:
            test.build_error = verify_unload_layout(builddir)
        # A TEST_RUN_OUTPUT block may list alternatives separated by a line holding only OR.
        expected = [alt for block in multiline("TEST_RUN_OUTPUT", text) for alt in re.split(r"\nOR\n", block)]
        output_filter = re.search(r"(?m)^[ \t]*TEST_RUN_OUTPUT_FILTER[ \t]+(.+)$", text)
        crashes = bool(re.search(r"\bTEST_CRASHES\b", text))
        # test.pl's run environment: the runtime prints "objc[pid]: HALTED" and exits instead of
        # crashing, and freed memory is scribbled.
        if crashes:
            test.env["OBJC_DEBUG_DONT_CRASH"] = "YES"
        if not re.search(r"\bTEST_NO_MALLOC_SCRIBBLE\b", text):
            test.env["MallocScribble"] = "1"
        return test, None, {"expected": expected, "crashes": crashes,
                            "output_filter": output_filter[1].strip() if output_filter else ""}

    # test.pl gettests(): a file is a test when a line starts with TEST_ (after comment characters);
    # the other sources are helpers that TEST_BUILD recipes compile.
    files = sorted(p for p in testdir.iterdir() if p.suffix in EXT_LANGUAGE and
                   re.search(r"(?m)^[/*\s]*TEST_", p.read_text(errors="replace")))
    tests = []
    meta = {}
    for test, skip, info in c.parallel(one, files):
        if skip:
            test.build_error, test.skip = "", info
        else:
            meta[test.name] = info
        tests.append(test)
    (out / "expectations.json").write_text(json.dumps(meta, indent=1))
    return tests


def run_in(cmd, cwd):
    proc = subprocess.run(cmd, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace")
    return "" if proc.returncode == 0 else (proc.stderr or proc.stdout or f"exit {proc.returncode}").strip()


def expectation(ctx, name):
    return json.loads((ctx.out / "objc4" / "expectations.json").read_text()).get(name, {})


def classify(result, ctx):
    info = expectation(ctx, result.name)
    # Match test.pl's per-test filters and verbose/warning passes. Keep
    # deliberate blank lines for multiline patterns, and never let a filter
    # swallow a BAD verdict or manufacture success from a helper's output.
    omit = re.compile(info["output_filter"]) if info.get("output_filter") else None
    filtered = []
    for line in result.output.splitlines():
        # Also reject an old ARC binary if its transcript is reclassified
        # without the current build-time import checks.
        if result.name == "objc4/unload" and result.exit_code == 0 and line == "WARN: rdar://11368528 confused by Foundation":
            result.status, result.detail = "FAIL", "unload.m took the ARC branch without testing bundle unloading"
            return result
        if line.startswith(("VERBOSE: ", "WARN:")) or re.match(r"^alchemy(-fx)?: (warning|note|info)", line):
            continue
        if omit and not line.startswith(("BAD:", "OK:")) and omit.search(line):
            continue
        filtered.append(line)
    text = "\n".join(filtered) + "\n"
    lines = [line for line in filtered if line]
    name = result.name.split("/", 1)[1]
    bad = [l for l in lines if l.startswith("BAD:")]
    patterns = [re.sub(r"CRASHED: SIG\w+\n?", "", p) for p in info.get("expected", [])]
    if result.status == "TIMEOUT":
        result.detail = "timed out"
        return result
    if name in PREMAIN_ABORTS:
        # test.pl matches the entire guest diagnostic. macOS aborts (SIGABRT).
        # Alchemy stops the guest and the CLI repeats the reason on exit 1.
        # A partial match, extra output or unrelated signal is a failure.
        diagnostic = re.fullmatch(r"objc\[[0-9]+\]: (.+)", lines[0]) if lines else None
        ok = bool(diagnostic and any(re.fullmatch(p, lines[0]) for p in patterns) and
                  ((result.exit_code == -6 and len(lines) == 1) or
                   (result.exit_code == 1 and lines[1:] == ["alchemy: " + diagnostic[1]])))
    elif info.get("crashes"):
        # A run without OBJC_DEBUG_DONT_CRASH (older test lists) dies by a signal and prints no HALTED line.
        if result.exit_code is not None and result.exit_code < 0:
            patterns = [re.sub(r"\n?objc\\\[\\d\+\\\]: HALTED", "", p) for p in patterns]
        # A fatal diagnostic followed by test.h's BAD means the guest
        # resumed and the test itself exited with a failure status.
        ok = not bad and result.exit_code not in (0, None) and (not patterns or any(re.search(p, text) for p in patterns))
    elif patterns:
        # A marker printed before a fault is not a successful ordinary run.
        # test.pl anchors TEST_RUN_OUTPUT to the entire filtered transcript.
        ok = result.exit_code == 0 and not bad and any(re.fullmatch(p, text[:-1]) for p in patterns)
    else:
        ok = not bad and len(lines) >= 1 and lines[-1].startswith(f"OK: {name}") and result.exit_code == 0 and \
            all(l.startswith(f"OK: {name}") for l in lines)
    if ok:
        result.status, result.detail = "PASS", ""
    else:
        if result.status == "PASS":
            result.status = "FAIL"
        detail = bad[0] if bad else (lines[-1] if lines else "no output")
        if not info.get("crashes") and result.exit_code and not bad:
            # A fault often ends with the sentinel return PC. Keep the
            # diagnostic that led to the stack dump in the short CI summary.
            detail = next((line for line in reversed(lines)
                           if re.match(r"^alchemy(-fx)?: ", line)), detail)
            detail = f"exit {result.exit_code}: {detail}"
        result.detail = detail[:300]
    return result
