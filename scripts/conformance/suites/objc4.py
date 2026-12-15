"""objc4's runtime tests (objc4-951.7 test/, APSL-2.0), driven the way upstream test.pl drives them.

Each test file may carry TEST_CONFIG (conditions), TEST_BUILD (build commands), TEST_ENV,
TEST_RUN_OUTPUT (a regex the output must match), TEST_CRASHES and TEST_DISABLED. Without
TEST_BUILD the test is compiled alone. A run passes when its output is exactly "OK: <name>"
(test.h's succeed()) or matches TEST_RUN_OUTPUT, with no "BAD:" line. The configuration is
test.pl's default for macOS arm64: MEM=arc unless the test allows only mrc
or the ARC branch of future.m or unload.m would omit every assertion.

The defines.sh, headers.sh and include-warnings checks use Alchemy's own Objective-C headers.
Their trivial executables have no runtime assertions, so successful builds remain SKIP. Unsupported
shell recipes, test.pl internals (TESTLIB, XCRUN, SDK_PATH, ...) and Swift remain SKIP.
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
    """test.pl accepts a directive on the opening comment line and END */."""
    blocks = re.findall(rf"(?ms)\b{re.escape(key)}[ \t]*\n(.*?)^[ \t]*END[ */\t]*$", text)
    if key == "TEST_RUN_OUTPUT":
        # Indentation and empty lines are part of the output regex. Only
        # the newline separating the last line from END is structural.
        return [b.removesuffix("\n") for b in blocks]
    return ["\n".join(line.strip() for line in b.strip("\n").splitlines()) for b in blocks]


def run_expectations(text):
    # A TEST_RUN_OUTPUT block can list alternatives separated by a line holding only OR.
    expected = [alt for block in multiline("TEST_RUN_OUTPUT", text) for alt in re.split(r"\nOR\n", block)]
    output_filter = re.search(r"(?m)\bTEST_RUN_OUTPUT_FILTER[ \t]+(.+)$", text)
    return {"expected": expected, "crashes": bool(re.search(r"\bTEST_CRASHES\b", text)),
            "output_filter": output_filter[1].strip() if output_filter else ""}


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


def header_modes(script):
    """test.pl's four defaults followed by each standard requested by the pinned helper."""
    for language in ("c", "c++", "objective-c", "objective-c++"):
        yield language, "gnu++20" if language.endswith("++") else "gnu17"
    for variable, language in (("STDC", "c"), ("STDCXX", "c++")):
        loop = re.search(rf"(?m)^for {variable} in ([^;]+); do$", script)
        if not loop:
            raise ValueError(f"missing {variable} header matrix")
        for standard in shlex.split(loop[1]):
            if not standard.isdigit():
                raise ValueError(f"invalid {variable} standard {standard!r}")
            yield language, language + standard
            yield "objective-" + language, language + standard


def macro_baseline(headers):
    """defines.sh's non-objc prerequisites. Our sibling headers also use quoted includes."""
    local = {header.name for header in headers}
    prerequisites = set()
    for header in headers:
        for token in re.findall(r'(?m)^\s*#\s*include\s+([<"][^">]+[">])', header.read_text()):
            if token[1:-1].startswith("objc/") or (token.startswith('"') and token[1:-1] in local):
                continue
            prerequisites.add(token)
    return "".join(f"#if __has_include({token})\n#include {token}\n#endif\n" for token in sorted(prerequisites))


def check_sdk_headers(ctx, testdir, builddir, helper, mem):
    """Port the pinned compiler checks without invoking a shell or the success-only main."""
    root = c.REPO / "runtime" / "include"
    headers = sorted((root / "objc").glob("*.h"))
    if not headers:
        return "missing Alchemy objc headers"
    script = (testdir / helper).read_text()
    modes = list(header_modes(script))
    if len(modes) != 18 or "CFLAGS='-fsyntax-only -Wno-unused-function -D_OBJC_PRIVATE_H_'" not in script:
        return f"unrecognized {helper} compiler matrix"
    macros = helper == "defines.sh"
    if macros:
        baseline = macro_baseline(headers)
        expected = set((testdir / "defines.expected").read_text().splitlines())
    for language, standard in modes:
        cxx = language.endswith("++")
        # Keep Clang's builtin headers. No upstream sysroot or staged runtime
        # include directory may silently fill a missing Alchemy declaration.
        cmd = [str(ctx.clangxx if cxx else ctx.clang), "--target=arm64-apple-macos11",
               "-nostdlibinc", "-isystem", str(root), "-fblocks", "-Os", "-fno-color-diagnostics",
               *WARNINGS, "-Wshorten-64-to-32", "-x", language, f"-std={standard}",
               "-fsyntax-only", "-Wno-unused-function", "-D_OBJC_PRIVATE_H_"]
        if cxx:
            cmd.append("-nostdinc++")
        if mem == "arc" and language.startswith("objective-"):
            cmd.append("-fobjc-arc")
        label = f"{helper} {language} {standard}"
        if not macros:
            proc = subprocess.run([*cmd, *map(str, headers)], cwd=builddir, stdin=subprocess.DEVNULL,
                                  capture_output=True, text=True, errors="replace")
            if proc.returncode or proc.stderr.strip():
                return f"{label}: {proc.stderr.strip() or proc.stdout.strip() or proc.returncode}"
            continue
        # Each header is a separate translation unit. As in defines.sh,
        # compare the union of macro names, independent of replacement text.
        sets = []
        for files in ([], headers):
            proc = subprocess.run([*cmd, *map(str, files), "-", "-E", "-dM"], cwd=builddir,
                                  input=baseline, capture_output=True, text=True, errors="replace")
            if proc.returncode or proc.stderr.strip():
                return f"{label}: {proc.stderr.strip() or proc.returncode}"
            sets.append(set(re.findall(r"(?m)^#define [a-zA-Z_]\w*", proc.stdout)))
        introduced = sets[1] - sets[0]
        if not introduced:
            return f"{label}: no objc macro output"
        unexpected = introduced - expected
        if unexpected:
            return f"{label}: unexpected macros {', '.join(sorted(unexpected))}"
    return ""


def check_include_warnings(ctx, path, builddir, warning_flags):
    # Give the *unmodified* includes.c and its test.h the normal conformance
    # sysroot for libc, Mach and libc++. Only replace the objc include tree.
    sdk = builddir / "sdk"
    shutil.copytree(c.REPO / "runtime" / "include" / "objc", sdk / "objc")
    for language in ("c", "c++", "objective-c", "objective-c++"):
        cxx = language.endswith("++")
        for mem in (("mrc", "arc") if language.startswith("objective-") else ("mrc",)):
            cmd = [str(ctx.clangxx if cxx else ctx.clang), "-isystem", str(sdk),
                   *ctx.cflags(cxx=cxx), *WARNINGS, "-Wshorten-64-to-32", "-x", language,
                   "-std=gnu++20" if cxx else "-std=gnu17", *warning_flags, "-fsyntax-only"]
            if mem == "arc":
                cmd.append("-fobjc-arc")
            proc = subprocess.run([*cmd, str(path)], cwd=builddir, stdin=subprocess.DEVNULL,
                                  capture_output=True, text=True, errors="replace")
            output = proc.stderr + proc.stdout
            # The pinned pipeline removes include traces and then keeps lines
            # containing 'objc'. A compiler error still fails if grep missed it.
            found = []
            primary = ""
            for line in output.splitlines():
                if "In file" in line:
                    continue
                if ": warning:" in line or ": error:" in line:
                    primary = line
                if "objc" in line:
                    # The definition in an objc header can appear only in
                    # a note following a diagnostic in another header.
                    if ": note:" in line and primary and primary not in found:
                        found.append(primary)
                    found.append(line)
            if proc.returncode or found:
                reason = "\n".join(found) or output.strip() or str(proc.returncode)
                return f"include-warnings {language} {mem}: {reason}"
    return ""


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
            if name in ("00-defines", "01-headers"):
                helper = name.split("-", 1)[1] + ".sh"
                lines = script.splitlines()
                args = [f"$DIR/{helper}", "$C{TESTINCLUDEDIR}", "$C{TESTLOCALINCLUDEDIR}",
                        "$C{COMPILE_C}", "$C{COMPILE_CXX}", "$C{COMPILE_M}", "$C{COMPILE_MM}", "$VERBOSE"]
                if (len(recipe) != 1 or len(lines) != 2 or shlex.split(lines[0]) != args or
                        lines[1] != f"$C{{COMPILE_C}} $DIR/{name}.c -o {name}.exe"):
                    return test, "SKIP", "unsupported SDK header recipe"
                try:
                    test.build_error = check_sdk_headers(ctx, testdir, builddir, helper, mem)
                except (OSError, ValueError) as error:
                    test.build_error = f"{helper}: {error}"
                if test.build_error:
                    return test, None, {}
                return test, "SKIP", f"BOILERPLATE: {helper} checked Alchemy SDK in 18 modes (build only)"
            if name == "imports":
                return test, "SKIP", "BOILERPLATE: nm audit requires a real libobjc.A.dylib, only a link stub is available"
            if name == "include-warnings":
                prefix = "$C{COMPILE} $DIR/include-warnings.c -o include-warnings.exe "
                pipe = " 2>&1 | grep -v 'In file' | grep objc || true"
                flags = shlex.split(script.removeprefix(prefix).removesuffix(pipe))
                if (len(recipe) != 1 or not script.startswith(prefix) or not script.endswith(pipe) or
                        flags[:2] != ["-Wsystem-headers", "-Weverything"] or
                        not all(re.fullmatch(r"-W[\w+-]+", flag) for flag in flags)):
                    return test, "SKIP", "unsupported include-warnings recipe"
                try:
                    includes = (testdir / "includes.c").read_text()
                    required = set(re.findall(r"(?m)^#include <objc/([^>]+)>", includes))
                    present = {header.name for header in (c.REPO / "runtime/include/objc").glob("*.h")}
                    if not required or not required <= present:
                        missing = ", ".join(sorted(required - present)) or "no declared objc headers"
                        return test, "SKIP", f"BOILERPLATE: incomplete SDK for include-warnings ({missing})"
                    test.build_error = check_include_warnings(ctx, path, builddir, flags)
                except (OSError, ValueError) as error:
                    test.build_error = f"include-warnings: {error}"
                if test.build_error:
                    return test, None, {}
                return test, "SKIP", "BOILERPLATE: Alchemy SDK include-warnings checked in 6 modes (build only)"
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
        info = run_expectations(text)
        # test.pl's run environment: the runtime prints "objc[pid]: HALTED" and exits instead of
        # crashing, and freed memory is scribbled.
        if info["crashes"]:
            test.env["OBJC_DEBUG_DONT_CRASH"] = "YES"
        if not re.search(r"\bTEST_NO_MALLOC_SCRIBBLE\b", text):
            test.env["MallocScribble"] = "1"
        return test, None, info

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
    elif info.get("crashes") and any(": HALTED\nOK: " in p for p in patterns):
        # A child can halt while its parent verifies waitpid and calls
        # succeed(). Require that exact upstream transcript and a clean
        # parent exit. Ordinary fatal tests still require a nonzero exit.
        ok = (result.exit_code == 0 and not bad and len(lines) >= 2 and
              re.fullmatch(r"objc\[[0-9]+\]: HALTED", lines[-2]) is not None and
              re.fullmatch(rf"OK: {re.escape(name)}\.(?:m|mm|c|cc|cpp)", lines[-1]) is not None and
              any(re.fullmatch(p, text[:-1]) for p in patterns if ": HALTED\nOK: " in p))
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
