# Alchemy SDK and toolchain roadmap

## What works today

The [SDK builder](../scripts/build_alchemy_sdk.py) stages an
`arm64-apple-macos11` sysroot with project headers, Clang modules, generated
link stubs and a SHA-256 manifest. It uses host Clang and `ld64.lld` and
verifies the resulting guest programs under `alchemy-fx` at two load addresses.
From a [configured Windows FX build](ALCHEMY_BUILD.md), run the following
from the repository root. Choose a new output directory.

```powershell
cmake --build build --config Release --target alchemy-fx alchemy_personality_fixtures --parallel 2
python -I scripts/build_alchemy_sdk.py --build build --out artifacts/AlchemySDK-arm64
```

See the [SDK guide](../runtime/README.md#building-an-alchemy-sdk) for the
optional Blender source check. The [Linux port record](ALCHEMY_HOST_LINUX.md)
also reports running LLVM 23 guest tools.

The [Mac tool checks](ALCHEMY_TOOL_COMPARISON.md#check-real-mac-programs-without-collecting-timings)
also build local projects with the staged SDK on Windows. The CMake check
runs a configure-time program, builds with Ninja and verifies incremental
recompilation after a header edit. The Cargo check runs a build script and
verifies which artifacts stay fresh after changing an environment variable
or a source input. Both checks use guest ARM64 compilers and linkers.

## Compile and link with translated macOS LLVM

[Verify the guest toolchain](../scripts/apps-wave/verify_llvm_sdk.py) with
the staged SDK above. The Windows x64 check used the macOS ARM64 LLVM 23.1.5
distribution with its original directory structure and the project's
[LLVM](../scripts/build_alchemy_llvm.ps1) and [libxml2](../scripts/build_alchemy_libxml2.ps1)
guest libraries. Adjust the LLVM path to the extracted distribution.

```powershell
python -I scripts/apps-wave/verify_llvm_sdk.py --engine build/Release/alchemy-fx.exe `
  --llvm-bin C:/tools/LLVM-23.1.5-macOS-ARM64/bin --sdk artifacts/AlchemySDK-arm64
```

The default runtime directories are `artifacts/alchemy-llvm-arm64` and
`artifacts/alchemy-libxml2-arm64`. Override them with `--runtime` and
`--libxml2`. The script checks the SDK manifest, clears missing-symbol probe
overrides and builds in a fresh temporary directory. Every tool runs through FX.

* Clang compiles the [POSIX fixture](../tests/sdk/posix.c) to an ARM64 object.
  `llvm-ar` puts it in a static library. `ld64.lld` resolves the entry point
  from that archive. The program checks memory mapping, pipes and child status.
* The Clang driver builds the [AppKit guest](../tests/fixtures/macos/sdk_customer.m).
  Include and linker traces must show the staged AppKit and Foundation headers
  and framework stubs. The guest checks view geometry and button properties.
* The Clang++ driver builds the [C++ exception fixture](../scripts/apps-wave/fixtures/hello.cpp)
  against the guest LLVM libraries. The test exercises throw and catch
  without requiring C++ standard library headers.

Both driver runs must launch a guest `ld64.lld` child. For all three programs
the script checks the ARM64 executable header, exit status and exact output
at the default load address and `0x120000000`. The verifier requests only the
child launch trace and reports pass or failure for each step. The check
covers small guest builds.
Rebuilding LLVM itself and comparing the resulting programs on a Mac remain open.

## Original milestones (2026-10-14)

1. First, run the normal macOS LLVM/clang through Transmute/Alchemy, compile small C++ programs with it, and run those programs again through Alchemy.
2. Then ship a clang and a basic set of tools, the way macOS ships them.
3. Only after that, compile full LLVM with the shipped clang.
4. Later, possibly build bigger things such as Blender from source.

The goal is to produce macOS binaries using project-authored SDK interfaces
and tools with recorded provenance. The staged SDK excludes Xcode, Apple's
SDK and Apple binaries.

## T0: Proposed inputs
- **Official LLVM 19.1.5 macOS ARM64 release tarball** (`LLVM-19.1.5-macOS-ARM64.tar.xz`, github.com/llvm/llvm-project/releases, Apache-2.0 with the LLVM exception). Pin it and record its SHA-256 in `artifacts/alchemy-llvm-toolchain/provenance.json`.
- **Optional quick track:** the Windows ARM64 release (`LLVM-19.1.5-woa64.exe`), extracted rather than installed. Run it under transmute-fx as a Windows-personality compile benchmark.

## T1: The macOS clang runs under Alchemy and builds small programs
- **Get the tools running.** Pass the path to each ARM64 Mach-O executable to `alchemy-fx`, with its required `--runtime-dir` options. Exercise Clang, `ld64.lld`, `llvm-ar`, `llvm-nm` and `llvm-objdump` with `ALCHEMY_PROBE_MISSING` unset.
- **Compile.** Use `--target=arm64-apple-macos11 -isysroot <Alchemy SDK>` with the staged sysroot. Compile a source file with guest Clang and link it with the guest `ld64.lld`. Verify that the driver can launch the linker through `posix_spawn`.
- **Corpus:** hello world (C and C++); STL-heavy code; exceptions across dylibs; threads and atomics; `std::filesystem`; iostreams/locale; ObjC + Foundation; the existing `tests/fixtures/macos/*` sources; a couple of small open-source CLIs (e.g. `zlib` examples, `lua`, `sqlite3` shell).
- **Run** every output under alchemy-fx and alchemy (interpreter/JIT, two load bases).
- **Differential check.** Compare objects produced by VS's native Clang 19.1.5 and the translated macOS Clang 19.1.5. Match targets, headers and flags, normalize paths and timestamps, and investigate differences in toolchain builds and metadata before attributing a mismatch to translation.
- **Optional Transmute variant:** the Windows ARM64 clang-cl under transmute-fx builds the same corpus for x64 Windows, with the same byte-identical check.
- **Measure:** compile time versus native clang, per file and per corpus.

## T2: The Alchemy SDK
- **Headers:** grow `runtime/include` into a coherent macOS SDK profile: POSIX, BSD, `mach/*`, `sys/*`, `dispatch`, `os/*`, `CoreFoundation`, `Foundation`, `objc`, plus the AppKit/Metal/QuartzCore declarations we already have. Write everything from public documentation and man pages.
- **Header tests** compare struct sizes, offsets and constants against what the providers implement. The 2026-10-13 `wint_t` mismatch is the kind of bug these catch.
- **Link stubs.** The current builder generates `.tbd` files from the registration audit of the selected engine. A successful link verifies the presence of the requested symbols. Selector behavior, ABI compatibility and feature support still need runtime checks.
- **Layout and wrappers:** `SDKs/Alchemy.sdk` with `SDKSettings.json`, an `xcrun`/`xcode-select`-style shim, and `alchemy cc` / `alchemy c++` wrappers. Building against the SDK works both from Windows (VS clang) and inside the guest.

## T3: Ship a base system with the runtime ("what macOS ships")
- **Toolchain:** `/usr/bin/clang`, `clang++`, `cc`, `c++`, `ld`, `ar`, `ranlib`, `nm`, `strip`, `otool`-equivalent (`llvm-objdump`), `lipo`-equivalent (`llvm-lipo`), `install_name_tool`-equivalent (`llvm-install-name-tool`), `dsymutil`. These are the official LLVM release binaries (redistributable under Apache-2.0); later we can rebuild them ourselves (T4).
- **Base tools:** `/bin/sh` (graduate from the built-in shell subset to a real permissively licensed shell built with our clang, e.g. a BSD-licensed sh), `make` (a permissively licensed implementation), and core utilities (`cp`, `mv`, `rm`, `mkdir`, `cat`, `sed`, `grep`, `find`, `xargs`, `tar` from permissively licensed sources). Check every license before shipping. Prefer BSD, MIT or Apache; avoid GPL in the shipped base unless it's clearly separated.
- **Packaging:** installed into the Alchemy root (`/usr/bin`, `/usr/lib`, `/Library/Developer/...`), with provenance per binary and an `alchemy toolchain install` command.
- **Process-spawn performance gate:** builds launch thousands of short processes. Every guest child is currently a new `alchemy-fx.exe` with a full loader start.
  - Measure `posix_spawn` → exit round-trip latency.
  - Add the fast paths needed: a warm translation cache for the toolchain images; preloaded runtime libraries; possibly a zygote/process-reuse server for hot tools like clang and ld.

## T4: Self-hosting LLVM
1. Build LLVM (clang + lld + llvm tools) **for arm64-apple-macos** with the shipped clang under Alchemy, using the shipped `cmake`/`ninja`. Either the official macOS cmake/ninja binaries under Alchemy, or native Windows cmake/ninja with a guest path bridge; decide in T3.
2. **Bootstrap check:** the stage-1 compiler is the official release, translated. The stage-2 compiler is built by stage 1. Stage 3 is built by stage 2 under Alchemy. **Stage 2 and stage 3 objects must be identical.**
3. Rebuild the runtime libraries (libc++, libc++abi, libunwind, compiler-rt) with our own stage-2 clang, and swap them in through the provenance-gated runtime identities.
4. Benchmark: full-build wall time versus native Windows clang building the same tree.

## T5: Build real applications from source
- **Candidates:** small, then medium, then large. CLIs first (sqlite, lua, zstd, cmake itself), then a GUI ObjC/AppKit sample app, then **Blender for macOS from source**.
- **What Blender needs.** Build or obtain compatible macOS dependency libraries and cover the AppKit, Metal, QuartzCore and CoreVideo headers Blender uses. Exercise the resulting code to catch gaps that compile and link checks miss.
- **Gate:** the source-built Blender runs under Alchemy like the official binary (M4 scenarios, the headless Cycles regression).

## Risks and notes
- **Header ABI fidelity:** our headers must match real macOS layouts exactly; otherwise binaries would work under Alchemy but not on a real Mac. Test layouts against public ABI documentation and the official binaries' expectations, e.g. imported symbol signatures and struct sizes used by the official LLVM build.
- **Licensing:** what we ship (LLVM binaries, shells, tools) must be redistributable. Track provenance and licenses per file, like the expat, LLVM runtime and robin-map entries.
- **Original ordering.** T1 → T2 → T3 → T4 → T5. SDK work can also proceed independently using the host compiler.

## Cross-cutting requirement (user, 2026-10-14): outputs must also run on real macOS

The goal across T1–T5 is for the same ARM64 binaries to run on macOS and under Alchemy. The items below describe proposed acceptance criteria.
- **Exact ABI headers.** SDK headers must match Apple's public ABI exactly: struct layouts, constants, macro values, inline-function behavior, symbol names (including any `$DARWIN_EXTSN`-style variants), and the `TargetConditionals`/`Availability` semantics. "Consistent with our providers" is not enough. Sources remain public documentation and man pages; nothing is copied from Apple's SDK or APSL headers. A header/ABI test suite compiles probes for `sizeof`/`offsetof`/constants. Its expected values come from public specs and are confirmed on a real Mac (see validation below).
- **Link stubs.** Verify install names, compatibility versions and symbol availability for each target macOS release. A future validation step could intersect generated stubs with export lists measured on a Mac using `dlsym` or `nm`. The current registration audit checks Alchemy's providers only.
- **libc++ policy.** System `/usr/lib/libc++.1.dylib` on a real Mac is Apple's build. Programs compiled against libc++ 19 headers can reference symbols an older macOS libc++ lacks. Default mode: link libc++/libc++abi statically, or bundle our own libc++ under a non-Apple install name via `@rpath`; both work on Mac and under Alchemy. Optional "system libc++" mode: enable libc++ availability markup for the deployment target and validate on a real Mac.
- **Load commands and signing.** Correct `LC_BUILD_VERSION` (platform macOS, minos/sdk), and chained fixups for macOS ≥ 12 targets (classic binds for 11). Mandatory ad-hoc code signing for arm64: LLD's `-adhoc_codesign`, verified by `codesign --verify` on a real Mac. Developer ID signing and notarization for distribution is a later, separate step that needs the user's certificates.
- **Frameworks.** Our AppKit/Metal/Foundation declaration headers may stay subsets. Everything they declare must match Apple's real selectors, signatures, types and enum values.
- **Real-Mac validation gate.** Run each phase's corpus on an ARM64 Mac and under Alchemy, record the OS version and compare outputs. The [native conformance workflow](../.github/workflows/conformance-macos.yml) already does native runs of upstream suites built with a separate sysroot. It does not validate the full T1–T5 corpus.
