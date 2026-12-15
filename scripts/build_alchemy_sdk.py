"""Build a relocatable ARM64 Alchemy sysroot and exercise it with a real guest.

Usage: python -I scripts/build_alchemy_sdk.py --build build-fx --out artifacts/AlchemySDK-arm64
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
TARGET = "arm64-apple-macos11"


def build_tool(build, key, fallback):
    cache = build / "CMakeCache.txt"
    if cache.is_file():
        for line in cache.read_text(encoding="utf-8").splitlines():
            if line.startswith(key + ":"):
                candidate = Path(line.partition("=")[2])
                if candidate.is_file():
                    return str(candidate)
    return fallback


def stage_headers(sdk):
    usr = sdk / "usr"
    shutil.copytree(ROOT / "runtime/include", usr / "include")
    # Swift's overlay has its own Foundation, AppKit and ObjectiveC modules.
    # Enable automatic discovery of the SDK map only inside the staged SDK.
    (usr / "include/Alchemy.modulemap").rename(usr / "include/module.modulemap")
    (usr / "objc").mkdir()
    shutil.copyfile(ROOT / "runtime/objc/AlchemyObjC.h", usr / "objc/AlchemyObjC.h")


def assemble(sdk, temp, engine, fixture, env):
    # doctor installs the same providers as a normal GUI launch. It only
    # inspects the supplied Mach-O and does not execute its entry point.
    inventory = temp / "providers.tsv"
    subprocess.run([engine, "doctor", fixture], env=dict(env, ALCHEMY_REGISTRATION_AUDIT=str(inventory)),
                   check=True, stdout=subprocess.DEVNULL)
    stubs = temp / "stubs"
    subprocess.run([sys.executable, "-I", ROOT / "scripts/apps-wave/inventory_to_tbd.py", inventory, stubs],
                   check=True, stdout=subprocess.DEVNULL)
    usr = sdk / "usr"
    frameworks = sdk / "System/Library/Frameworks"
    frameworks.mkdir(parents=True)
    (usr / "lib").mkdir(parents=True)
    shutil.copyfile(ROOT / "LICENSE", sdk / "LICENSE")
    for path in stubs.iterdir():
        directory = frameworks if path.is_dir() else usr / "lib"
        path.rename(directory / path.name)
    files = {path.relative_to(sdk).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
             for path in sorted(sdk.rglob("*")) if path.is_file()}
    manifest = {"target": TARGET, "runtime": "Alchemy", "sha256": files}
    (sdk / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


def verify(sdk, temp, engine, compiler, linker, env, blender_source, llvm_source):
    # Only use the staged headers, compiler builtins and generated interfaces.
    # Test the normal -isysroot / -framework search paths, including a space.
    obj = temp / "customer.o"
    app = temp / "customer"
    failures = []

    def failed(name, reason):
        failures.append(name)
        print(f"SDK failure in {name}: {reason}", flush=True)

    def compile_source(name, *args, source=None, target=TARGET):
        flags = [compiler, "--target=" + target, "-isysroot", sdk, "-Werror"]
        result = subprocess.run([*flags, *args], input=source, text=True, env=env)
        if result.returncode:
            failed(name, f"compiler exited with status {result.returncode}")
        return result.returncode == 0

    include = sdk / "usr/include"
    headers = sorted(include.rglob("*.h"))
    for path in headers:
        # A combined translation unit can mask missing includes.
        name = path.relative_to(include).as_posix()
        compile_source(name, "-x", "objective-c", "-fsyntax-only", "-", source=f"#import <{name}>\n")
    print(f"Checked {len(headers)} standalone headers ({len(failures)} failed).")
    modules = re.findall(r"^module (\w+) ", (include / "module.modulemap").read_text(encoding="utf-8"), re.M)
    imports = "".join(f"@import {name};\n" for name in modules)
    module_flags = ["-fmodules", f"-fmodules-cache-path={temp / 'module-cache'}", "-fblocks", "-fobjc-arc"]
    for language in ("objective-c", "objective-c++"):
        if compile_source(f"module imports ({language})", *module_flags, "-x", language, "-fsyntax-only", "-", source=imports):
            print(f"Imported {len(modules)} modules in {language}.")
    sample = ROOT / "tests/fixtures/macos/sdk_customer.m"
    compile_source(f"{sample.name} (objective-c++)", "-x", "objective-c++", "-fsyntax-only", sample)
    tests = ROOT / "tests/sdk"
    # Check annotation diagnostics at two deployment targets, including a
    # caller-selected SDK ceiling. Clang -verify also rejects unexpected warnings.
    diagnostics = ["-fsyntax-only", "-Wno-error", "-Wunguarded-availability",
                   "-Xclang", "-verify", "-Xclang", "-verify-ignore-unexpected=note"]
    compile_source("availability.c", *diagnostics, "-DEXPECTED_MIN=110000", "-DEXPECTED_SDK=110000",
                   tests / "availability.c")
    compile_source("availability.c (override)", *diagnostics, "-D__MAC_OS_X_VERSION_MAX_ALLOWED=130400",
                   "-DEXPECTED_MIN=130100", "-DEXPECTED_SDK=130400", tests / "availability.c",
                   target="arm64-apple-macos13.1")
    cocoa = ["AppKit", "Foundation"]
    process_fork = (engine is None or (os.name == "nt" and engine.name.lower() == "alchemy-fx.exe") or
                    (sys.platform.startswith("linux") and engine.name == "alchemy-fx"))
    fork_modes = ("worker", "process") if process_fork else ("worker",)
    cases = [
        (sample, [], cocoa, "Alchemy SDK passed"),
        (tests / "modules.m", [*module_flags, "-fno-objc-exceptions"], [], "SDK modules passed"),
        (tests / "objc_runtime.m", ["-fno-objc-exceptions"], [], "SDK Objective-C runtime passed"),
        (tests / "objc_hash_table.m", ["-std=c11", "-Wno-deprecated-declarations", "-fno-objc-exceptions"],
         [], "SDK Objective-C hash tables passed"),
        (tests / "objc_lifetime.m", ["-fno-objc-exceptions"], ["Foundation"], "SDK Objective-C lifetime passed"),
        (tests / "objc_release_race.m", ["-fno-objc-arc", "-fno-objc-exceptions", "-fblocks"],
         [], "SDK Objective-C concurrent release passed"),
        (tests / "dispatch_autorelease.m", ["-fno-objc-arc", "-fno-objc-exceptions", "-fblocks"],
         [], "SDK dispatch autorelease passed"),
        (tests / "oslog.m", ["-fno-objc-exceptions", "-fblocks"], ["Foundation", "OSLog"], "SDK oslog passed"),
        (tests / "posix.c", ["-std=c11", "-fblocks"], [], "SDK POSIX passed"),
        (tests / "stack_walk.c", ["-std=c11", "-fblocks", "-fno-omit-frame-pointer"], [], "SDK stack walk passed"),
        (tests / "os_bsd.c", ["-std=c11", "-fblocks"], [], "SDK OS BSD passed"),
        (tests / "fork_environment.c", ["-std=c11"], [], "SDK fork environment passed",
         *fork_modes, *(("auto",) if process_fork else ())),
        (tests / "fork_atfork.c", ["-std=c11"], [], "SDK pthread_atfork passed", *fork_modes),
        (tests / "interval_timers.c", ["-std=c11"], [], "SDK interval timers passed", *fork_modes),
        *([(tests / "fork_threads.c", ["-std=c11"], [], "SDK fork threads passed", "process"),
           (tests / "fork_default.c", ["-std=c11"], [], "SDK default fork passed"),
           (tests / "fork_pthread.c", ["-std=c11"], [], "SDK pthread caller fork passed", "default", "process"),
           (tests / "catalog.c", ["-std=c11"], [], "SDK message catalogs passed", "process"),
           (tests / "rwlock.c", ["-std=c11"], [], "SDK pthread rwlock passed", "process"),
           (tests / "sysv_ipc.c", ["-std=c11"], [], "SDK System V IPC passed", "process"),
           (tests / "sysv_shm.c", ["-std=c11"], [], "SDK System V shared memory passed", "process"),
           (tests / "fork_signals.c", ["-std=c11"], [], "SDK fork signals passed", "process"),
           (tests / "fork_objc.m", ["-fno-objc-exceptions"], [], "SDK Objective-C fork passed", "process"),
           (tests / "fork_sync.m", ["-fno-objc-arc", "-fobjc-exceptions"], [],
            "SDK Objective-C monitor fork passed", "process"),
           (tests / "fork_initialize.m", ["-fno-objc-exceptions"], ["Foundation"],
            "SDK Objective-C initializer fork passed", "process"),
           (tests / "fork_initialize_peers.m", ["-fno-objc-exceptions"], ["Foundation"],
            "SDK Objective-C peer initializer fork passed", "process")]
          if process_fork else []),
        (tests / "aio.c", ["-std=c11"], [], "SDK asynchronous I/O passed"),
        (tests / "calendar.c", ["-std=c11"], [], "SDK calendar passed"),
        (tests / "math.c", ["-std=c11", "-fno-builtin"], [], "SDK math passed"),
        (tests / "signals.c", ["-std=c11"], [], "SDK signals passed"),
        *([(tests / "mmap.c", ["-std=c11"], [], "SDK mmap passed")] if process_fork else []),
        (tests / "dynamic_frameworks.c", ["-std=c11"], [], "SDK dynamic frameworks passed"),
        (tests / "text.c", ["-std=c11"], [], "SDK text passed"),
        (tests / "wide_stdio.c", ["-std=c11"], [], "SDK wide stdio passed"),
        (tests / "directory.c", ["-std=c11"], [], "SDK directory passed"),
        (tests / "threads.c", ["-std=c11"], [], "SDK threads passed"),
        *([(tests / "mach_threads.c", ["-std=c11"], [], "SDK Mach threads passed")] if process_fork else []),
        (tests / "thread_cancel.c", ["-std=c11"], [], "SDK pthread cancellation passed"),
        (tests / "thread_main_exit.c", ["-std=c11"], [], "SDK pthread main exit passed"),
        (tests / "thread_backlog.c", ["-std=c11"], [], "SDK pthread backlog passed"),
        (tests / "collections_ui.m", ["-fno-objc-exceptions"], ["Foundation", "AppKit"], "SDK collections UI passed"),
        (tests / "operations.m", ["-fblocks", "-fno-objc-exceptions"], ["Foundation"], "SDK operations passed"),
        (tests / "bitmap.m", ["-fno-objc-exceptions"], ["AppKit", "Foundation", "CoreGraphics"], "SDK AppKit bitmap passed"),
        (tests / "layout.m", ["-fno-objc-exceptions"], ["AppKit", "Foundation"], "SDK AppKit layout passed"),
        (tests / "pointers.m", ["-fno-objc-exceptions", "-fno-blocks"], ["Foundation"], "SDK pointers passed"),
        (tests / "calendar.m", ["-fno-objc-exceptions"], ["Foundation"], "SDK calendar passed"),
        (tests / "text_pipeline.m", ["-fblocks", "-fno-objc-exceptions"], ["Foundation"], "SDK text pipeline passed"),
        (tests / "controllers.m", ["-fblocks", "-fno-objc-exceptions"], cocoa, "SDK controllers passed"),
        (tests / "toolbar_controls.m", ["-fblocks", "-fno-objc-exceptions"], cocoa, "SDK toolbar controls passed"),
        (tests / "appkit_views.m", ["-fblocks", "-fno-objc-exceptions"], cocoa, "SDK AppKit views passed"),
        (tests / "pasteboard.m", ["-fblocks", "-fno-objc-exceptions"], cocoa, "SDK pasteboard passed"),
        (tests / "metal_texture.m", ["-fblocks", "-fno-objc-exceptions"], ["Metal", "Foundation"],
         "SDK Metal texture passed"),
        (tests / "foundation_compat.m", ["-fblocks", "-fno-objc-exceptions"], ["Foundation"],
         "SDK Foundation compatibility passed"),
        (tests / "formatters.m", ["-fblocks", "-fno-objc-exceptions"], ["Foundation"], "SDK formatters passed"),
        (tests / "dispatch.c", ["-std=c11", "-fblocks"], [], "SDK dispatch passed"),
        (tests / "os_collections.c", ["-std=c11", "-fblocks"], [], "SDK OS collections passed"),
        (tests / "events.c", ["-std=c11"], ["CoreServices", "CoreFoundation"], "SDK events passed"),
        (tests / "mach.c", ["-std=c11"], [], "SDK Mach passed"),
        (tests / "common_crypto.c", ["-std=c11"], [], "SDK CommonCrypto passed"),
        (tests / "security.c", ["-std=c11"], ["Security", "CoreFoundation"], "SDK Security passed"),
        (tests / "accelerate.c", ["-std=c11"], ["Accelerate"], "SDK Accelerate passed"),
        (tests / "media.c", ["-std=c11"], ["CoreMedia", "CoreVideo", "CoreFoundation"], "SDK media passed"),
        (tests / "image_pipeline.c", ["-std=c11"], ["CoreGraphics", "ImageIO", "CoreFoundation"], "SDK image pipeline passed"),
        (tests / "plist.c", ["-std=c11"], ["CoreFoundation"], "SDK property lists passed"),
        (tests / "cf_urls.c", ["-std=c11"], ["CoreFoundation"], "SDK CF URLs passed"),
        (tests / "audio.c", ["-std=c11"], ["AudioToolbox", "AudioUnit", "CoreAudio"], "SDK audio passed"),
        (tests / "foundation.m", ["-fno-blocks"], ["Foundation"], "SDK foundation passed"),
        (tests / "foundation_io.m", ["-fblocks"], ["Foundation"], "SDK Foundation I/O passed"),
        (tests / "foundation_collections.m", ["-fblocks", "-fno-objc-exceptions"], ["Foundation"],
         "SDK Foundation collections passed"),
        (tests / "documents.mm", ["-std=c++17", "-fblocks", "-fobjc-arc", "-fno-objc-exceptions"],
         cocoa, "SDK documents passed"),
        (tests / "document_io.m", ["-fblocks", "-fobjc-arc", "-fno-objc-exceptions"],
         cocoa, "SDK document I/O passed"),
        (tests / "controls.m", ["-fblocks"], cocoa, "SDK controls passed"),
        (tests / "graphics.c", ["-std=c11"], ["CoreGraphics", "CoreFoundation", "CoreServices", "ImageIO"],
         "SDK graphics passed"),
        (tests / "abi.mm", ["-std=c++17", "-fobjc-arc", "-fno-objc-exceptions", "-fblocks"],
         cocoa, "SDK ABI passed"),
        (tests / "webkit.m", ["-fblocks"], ["WebKit", *cocoa], "SDK WebKit passed"),
        (tests / "metalfx.m", ["-fblocks", "-fno-objc-exceptions"], ["MetalFX", "Metal", "Foundation"],
         "SDK MetalFX passed"),
        (tests / "vision.m", ["-fblocks"], ["CoreML", "Vision", "CoreGraphics", "Foundation", "CoreFoundation"],
         "SDK Vision passed"),
    ]

    def run_at_both_addresses(name, marker, guest_env):
        outputs = []
        for args in ([], ["--load-base", "0x120000000"]):
            address = args[-1] if args else "default"
            try:
                run = subprocess.run([engine, *args, app], env=guest_env, text=True, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE if name == "foundation.m" else None, timeout=60)
            except subprocess.TimeoutExpired as error:
                failed(name, f"timed out at load base {address} after {error.timeout}s")
                continue
            if run.stderr:
                sys.stderr.write(run.stderr)
                if "SDK-log-" in run.stderr:
                    failed(name, f"redirected NSLog reached the host at load base {address}")
                    continue
            if run.returncode:
                failed(name, f"exit {run.returncode} at load base {address}, stdout {run.stdout!r}")
                continue
            outputs.append(run.stdout)
        if len(outputs) != 2:
            return
        if name == "metal_texture.m" and outputs == ["SDK Metal texture skipped (no device)\n"] * 2:
            print(f"Skipped {name} at both load addresses (no Metal device).")
            return
        if outputs != [marker + "\n"] * 2:
            failed(name, f"expected {marker!r} at both load addresses, got {outputs!r}")
            return
        print(f"Linked and ran {name} at both load addresses.")

    def link_and_run(name, objects, libraries, marker, *modes):
        if engine is None:
            return
        link = subprocess.run([linker, "-arch", "arm64", "-platform_version", "macos", "11.0", "11.0",
                               "-syslibroot", sdk, "-e", "_main", "-fixup_chains", *objects, *libraries,
                               "-lSystem", "-o", app], env=env)
        if link.returncode:
            failed(name, f"linker exited with status {link.returncode}")
            return
        if not modes:
            guest_env = env
            if name == "fork_default.c":
                guest_env = env.copy()
                guest_env.pop("ALCHEMY_FORK_MODE", None)
            run_at_both_addresses(name, marker, guest_env)
            return
        for mode in modes:
            guest_env = env.copy()
            if mode == "default":
                guest_env.pop("ALCHEMY_FORK_MODE", None)
            else:
                guest_env["ALCHEMY_FORK_MODE"] = mode
            if name == "fork_initialize_peers.m":
                guest_env["OBJC_DEBUG_DONT_CRASH"] = "YES"
            run_at_both_addresses(f"{name} ({mode})", marker, guest_env)

    for source, options, frameworks, marker, *modes in cases:
        if not compile_source(source.name, "-O1", "-fno-exceptions", *options, "-c", source, "-o", obj):
            continue
        libraries = [arg for framework in frameworks for arg in ("-framework", framework)]
        # modules.m relies on Clang's autolink entries for libobjc and all frameworks.
        if source.suffix in (".m", ".mm") and "-fmodules" not in options:
            libraries.append("-lobjc")
        link_and_run(source.name, [obj], libraries, marker, *modes)

    if blender_source:
        # Build the upstream file as its own translation unit. LTO drops unused
        # Blender allocator hooks because the driver uses a stack object.
        ghost = blender_source / "intern/ghost"
        paths = ghost / "intern/GHOST_SystemPathsCocoa.mm"
        options = ["-std=c++20", "-fblocks", "-O2", "-flto", "-DNDEBUG", "-fno-exceptions",
                   "-fno-rtti", "-fno-objc-exceptions", "-nostdinc++", "-Wno-deprecated-declarations",
                   "-isystem", llvm_source / "libcxx/include", "-isystem", llvm_source / "libcxxabi/include",
                   "-I", ghost, "-I", ghost / "intern", "-I", blender_source / "intern/guardedalloc",
                   "-I", blender_source / "source/blender/blenlib"]
        objects = []
        sources = (paths, tests / "blender_paths.mm")
        for source in sources:
            output = temp / (source.stem + ".o")
            if compile_source(source.name, *options, "-c", source, "-o", output):
                objects.append(output)
        if len(objects) == len(sources):
            link_and_run(paths.name, objects, ["-dead_strip", "-framework", "AppKit", "-framework", "Foundation",
                                             "-lobjc"], "SDK Blender paths passed")

    if failures:
        raise RuntimeError("SDK verification failed for " + ", ".join(dict.fromkeys(failures)))
    if engine is None:
        print(f"Compiled {len(cases)} guest programs without linking or executing them.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path, help="CMake tree or scratch directory for --compile-only")
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("--out", type=Path, help="new SDK directory")
    destination.add_argument("--check-only", action="store_true", help="discard the staged SDK after testing")
    destination.add_argument("--compile-only", action="store_true",
                             help="check the staged headers, modules and guest sources with Clang alone")
    parser.add_argument("--engine", type=Path, help="override path to alchemy-fx")
    parser.add_argument("--fixture", type=Path, help="Mach-O to inspect, defaults to macos/cf_bridge")
    parser.add_argument("--blender-source", type=Path, help="also compile and run Blender's Cocoa path queries")
    parser.add_argument("--llvm-source", type=Path, help="llvm-project source with libc++ headers for Blender")
    args = parser.parse_args()
    if bool(args.blender_source) != bool(args.llvm_source):
        parser.error("--blender-source and --llvm-source must be supplied together")
    engine = args.engine or args.build / ("Release/alchemy-fx.exe" if os.name == "nt" else "alchemy-fx")
    fixture = args.fixture or args.build / "macos/cf_bridge"
    if args.compile_only:
        if args.engine or args.fixture:
            parser.error("--compile-only does not use --engine or --fixture")
    else:
        for path in (engine, fixture):
            if not path.is_file():
                parser.error(f"missing {path}, build the engine and fixtures or pass --engine and --fixture")
    if args.out and args.out.name.endswith(".sdk") and not args.out.name.startswith("MacOSX"):
        parser.error("Clang infers a platform from *.sdk. Use a directory such as AlchemySDK instead")
    if args.out and args.out.exists():
        parser.error(f"destination already exists: {args.out}")
    env = dict(os.environ, ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1", ALCHEMY_NETWORK="loopback")
    for var in ("SDKROOT", "CPATH", "OBJC_INCLUDE_PATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
                "OBJCPLUS_INCLUDE_PATH", "ALCHEMY_PROBE_MISSING",
                "ALCHEMY_REGISTRATION_AUDIT"):
        env.pop(var, None)
    parent = args.out.parent if args.out else args.build
    parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="SDK staging ", dir=parent.resolve()) as directory:
        temp = Path(directory)
        sdk = temp / (args.out.name if args.out else "AlchemySDK")
        stage_headers(sdk)
        if not args.compile_only:
            assemble(sdk, temp, engine.resolve(), fixture.resolve(), env)
        verify(sdk, temp, None if args.compile_only else engine.resolve(),
               build_tool(args.build, "ALCHEMY_CLANG", "clang"),
               build_tool(args.build, "ALCHEMY_LD64_LLD", "ld64.lld"), env, args.blender_source, args.llvm_source)
        if args.out:
            sdk.rename(args.out)
    if not args.compile_only:
        print(f"Verified {args.out or 'the staged SDK'} at both load addresses.")


if __name__ == "__main__":
    main()
