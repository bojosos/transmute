"""Build a relocatable ARM64 Alchemy sysroot and exercise it with a real guest.

Usage: python -I scripts/build_alchemy_sdk.py --build build-fx --out artifacts/AlchemySDK-arm64
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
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
    shutil.copytree(ROOT / "runtime/include", usr / "include")
    (usr / "objc").mkdir()
    shutil.copyfile(ROOT / "runtime/objc/AlchemyObjC.h", usr / "objc/AlchemyObjC.h")
    shutil.copyfile(ROOT / "LICENSE", sdk / "LICENSE")
    for path in stubs.iterdir():
        directory = frameworks if path.is_dir() else usr / "lib"
        path.rename(directory / path.name)
    files = {path.relative_to(sdk).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
             for path in sorted(sdk.rglob("*")) if path.is_file()}
    manifest = {"target": TARGET, "runtime": "Alchemy", "sha256": files}
    (sdk / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


def verify(sdk, temp, engine, compiler, linker, env):
    # Only use the staged headers, compiler builtins and generated interfaces.
    # Test the normal -isysroot / -framework search paths, including a space.
    obj = temp / "customer.o"
    app = temp / "customer"
    flags = [compiler, "--target=" + TARGET, "-isysroot", sdk, "-Werror"]
    include = sdk / "usr/include"
    headers = sorted(include.rglob("*.h"))
    for path in headers:
        # A combined translation unit can mask missing includes.
        source = f"#import <{path.relative_to(include).as_posix()}>\n"
        subprocess.run([*flags, "-x", "objective-c", "-fsyntax-only", "-"], input=source, text=True,
                       check=True, env=env)
    print(f"Checked {len(headers)} standalone headers.")
    sample = ROOT / "tests/fixtures/macos/sdk_customer.m"
    subprocess.run([*flags, "-x", "objective-c++", "-fsyntax-only", sample], check=True, env=env)
    tests = ROOT / "tests/sdk"
    cocoa = ["AppKit", "Foundation"]
    cases = [
        (sample, [], cocoa, "Alchemy SDK passed"),
        (tests / "foundation.m", ["-fno-blocks"], ["Foundation"], "SDK foundation passed"),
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
    for source, options, frameworks, marker in cases:
        subprocess.run([*flags, "-O1", "-fno-exceptions", *options, "-c", source, "-o", obj],
                       check=True, env=env)
        libraries = [arg for framework in frameworks for arg in ("-framework", framework)]
        subprocess.run([linker, "-arch", "arm64", "-platform_version", "macos", "11.0", "11.0",
                        "-syslibroot", sdk, "-e", "_main", "-fixup_chains", obj, *libraries,
                        "-lobjc", "-lSystem", "-o", app], check=True, env=env)
        for args in ([], ["--load-base", "0x120000000"]):
            run = subprocess.run([engine, *args, app], env=env, text=True, stdout=subprocess.PIPE,
                                 timeout=60, check=True)
            if run.stdout != marker + "\n":
                raise RuntimeError(f"{source.name}: unexpected SDK probe output {run.stdout!r}")
        print(f"Linked and ran {source.name} at both load addresses.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path, help="configured CMake tree with alchemy-fx")
    parser.add_argument("--out", required=True, type=Path, help="new SDK directory")
    parser.add_argument("--engine", type=Path, help="override path to alchemy-fx")
    parser.add_argument("--fixture", type=Path, help="Mach-O to inspect, defaults to macos/cf_bridge")
    args = parser.parse_args()
    engine = args.engine or args.build / ("Release/alchemy-fx.exe" if os.name == "nt" else "alchemy-fx")
    fixture = args.fixture or args.build / "macos/cf_bridge"
    for path in (engine, fixture):
        if not path.is_file():
            parser.error(f"missing {path}, build the engine and fixtures or pass --engine and --fixture")
    if args.out.name.endswith(".sdk") and not args.out.name.startswith("MacOSX"):
        parser.error("Clang infers a platform from *.sdk. Use a directory such as AlchemySDK instead")
    if args.out.exists():
        parser.error(f"destination already exists: {args.out}")
    env = dict(os.environ, ALCHEMY_GUI_CLOAK="1", ALCHEMY_GUI_NO_ACTIVATE="1",
               ALCHEMY_GUI_NO_CRASH_DIALOG="1", ALCHEMY_NETWORK="loopback")
    for var in ("SDKROOT", "CPATH", "OBJC_INCLUDE_PATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
                "OBJCPLUS_INCLUDE_PATH", "ALCHEMY_PROBE_MISSING",
                "ALCHEMY_REGISTRATION_AUDIT"):
        env.pop(var, None)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="SDK staging ", dir=args.out.parent.resolve()) as directory:
        temp = Path(directory)
        sdk = temp / args.out.name
        assemble(sdk, temp, engine.resolve(), fixture.resolve(), env)
        verify(sdk, temp, engine.resolve(), build_tool(args.build, "ALCHEMY_CLANG", "clang"),
               build_tool(args.build, "ALCHEMY_LD64_LLD", "ld64.lld"), env)
        sdk.rename(args.out)
    print(f"Verified {args.out} at both load addresses.")


if __name__ == "__main__":
    main()
