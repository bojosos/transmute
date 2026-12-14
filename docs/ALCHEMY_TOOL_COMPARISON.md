# Comparing macOS tools under Alchemy, Scion, Darling and native macOS

[`compare_macos_tools.py`](../scripts/apps-wave/compare_macos_tools.py) runs four
macOS executables with the same SDK header tree. It checks
the results outside the guest. The SDK headers provide a reproducible workload
and contain no Apple binaries.

| Tool | Work | Pass condition |
|---|---|---|
| Ninja | Read a generated build graph with `-t commands headers` | Exact list of planned hash commands, in order |
| CMake | Run `-E sha256sum` on all headers | Every filename and digest matches Python's SHA-256 |
| CTest | Discover tests with `--show-only=json-v1` | One test per input, with the expected name and order |
| CPack | Build a ZIP with `-G ZIP` | Exactly one copy of each file with the correct size and SHA-256 |

Ninja plans commands and CTest discovers tests. Neither executes the generated
test commands. CPack must recreate the archive on each run. Its ZIP timestamps,
compression ratio and directory entries can differ. The checks compare payloads.

## Check real Mac programs without collecting timings

The [JavaScript tool checks](../scripts/apps-wave/verify_js_tools.py) use
local macOS ARM64 executables. The versions exercised here are
`@esbuild/darwin-arm64` 0.28.2 and `@biomejs/cli-darwin-arm64` 2.6.2.
Pass one or both binaries. Biome needs the guest LLVM libraries for unwinding.
The esbuild case also works without `--runtime`.

```powershell
python.exe -I scripts/apps-wave/verify_js_tools.py `
  --alchemy build-fx/Release/alchemy-fx.exe --runtime artifacts/alchemy-llvm-arm64 `
  --esbuild C:/tools/mac/esbuild --biome C:/tools/mac/biome
```

Each program runs in a temporary directory. esbuild bundles TypeScript
with a Unicode import. The check verifies the output bytes, metadata,
source URLs and embedded sources, then checks that a missing import fails
without producing a bundle. Biome discovers a project configuration and
formats a file under a path with spaces. The check verifies that a dry
run leaves the file alone and that a second check sees a clean file.
See also the [SwiftFormat project check](ALCHEMY_SWIFT.md#running-a-precompiled-macos-cli).

The [Node.js check](../scripts/apps-wave/verify_node_tools.py) runs a local
macOS ARM64 distribution, including its bundled npm. Node 26.13.0 and npm
11.20.0 passed here. The guest checks child arguments and working directories,
binary pipes, IPC messages, worker transfers, package exports and file
operations. A missing child directory must produce `ENOENT`, while a regular
file in its place produces `ENOTDIR`. The host checks the names, bytes and
SHA-512 integrity of the offline npm archive and verifies that a malformed
manifest leaves the previous archive unchanged. Lifecycle scripts are disabled.

```powershell
python.exe -I scripts/apps-wave/verify_node_tools.py `
  --alchemy build-fx/Release/alchemy-fx.exe --runtime artifacts/alchemy-llvm-arm64 `
  --node C:/tools/mac/node-v26.13.0-darwin-arm64/bin/node
```

The [Go toolchain check](../scripts/apps-wave/verify_go_tools.py) uses a local
macOS ARM64 Go distribution. It passed here with Go 1.27.3. It runs `gofmt`,
compiles a package both directly and through `go tool compile`, compares the
object bytes, then builds an archive that imports the first package. It also
checks a compiler error and confirms the driver reaped the compiler child on
both success and failure. The project, cache and home are temporary. Module
downloads, toolchain switching and cgo are disabled.

```powershell
python.exe -I scripts/apps-wave/verify_go_tools.py `
  --alchemy build-fx/Release/alchemy-fx.exe --goroot C:/tools/mac/go
```

This covers two local packages and the compiler driver. It does not exercise
linking a complete Go executable or building the standard library.

The [Rust check](../scripts/apps-wave/verify_rust_tools.py) runs macOS ARM64
`rustc` with its standard library, Clang and `ld64.lld`. It passed on Windows
x64 with Rust 1.99.1, LLVM 23.1.5 and a [staged Alchemy SDK](ALCHEMY_TOOLCHAIN_PLAN.md).
The check expects a type error for an invalid crate, compares the emitted
object with the compiler's saved code generation unit and verifies that the
guest Clang driver launches LLD. It runs a threaded binary at two load addresses.

```powershell
python.exe -I scripts/apps-wave/verify_rust_tools.py `
  --alchemy build-fx/Release/alchemy-fx.exe --sdk artifacts/AlchemySDK-arm64 `
  --llvm-bin C:/tools/LLVM-23.1.5-macOS-ARM64/bin `
  --rustc C:/tools/mac/rust-1.99.1-aarch64-apple-darwin/rustc/bin/rustc `
  --cargo C:/tools/mac/rust-1.99.1-aarch64-apple-darwin/cargo/bin/cargo
```

The optional `--cargo` check builds a [local package](../scripts/apps-wave/fixtures/cargo-offline)
offline with one job. Its build script generates Rust source from a text
file. Five builds cover a clean build, a cache hit, a changed `env!` value,
a changed input file and another cache hit. The check inspects Cargo's JSON
artifact reports and child launches, compares the generated source and runs
each resulting binary at both load addresses. It uses no registry dependencies.
The default guest libraries are under `artifacts/alchemy-llvm-arm64` and
`artifacts/alchemy-libxml2-arm64`. Cargo also uses `artifacts/alchemy-libcurl-arm64`.
Override these directories with `--runtime`, `--libxml2` and `--libcurl`.

The [CMake check](../scripts/apps-wave/verify_cmake_sdk.py) uses a local
macOS CMake.app, Ninja, LLVM and an Alchemy SDK. CMake discovers the Darwin
host and runs a configure-time test. The [project](../scripts/apps-wave/fixtures/cmake-sdk)
builds a static library and links an executable through the guest tools.
The host verifies child launches, the Mach-O image, CTest discovery and
program output with a spaced argument at two load addresses. It also checks
that an unchanged Ninja build skips the compiler and linker, then changes
a header and verifies the rebuilt program returns the new value.

```powershell
python.exe -I scripts/apps-wave/verify_cmake_sdk.py `
  --engine build-fx/Release/alchemy-fx.exe --sdk artifacts/AlchemySDK-arm64 `
  --llvm-bin C:/tools/LLVM-23.1.5-macOS-ARM64/bin `
  --cmake-bin C:/tools/CMake.app/Contents/bin --ninja C:/tools/ninja
```

The [media check](../scripts/apps-wave/verify_ffmpeg.py) uses the macOS ARM64
FFmpeg and ffprobe command-line tools. The 9.0.2 binaries passed at the default
load address and with `--load-base 0x120000000`. The test generates two
different 16×16 YUV frames and one second of stereo PCM, encodes them as FFV1
and FLAC in a Matroska file, then checks the stream metadata and every decoded
byte. It also checks the diagnostic for invalid input and verifies that the
files are unchanged. This exercises software codecs, files and binary pipes.
Hardware video acceleration and playback remain untested here.

```powershell
python.exe -I scripts/apps-wave/verify_ffmpeg.py `
  --alchemy build-fx/Release/alchemy-fx.exe --runtime artifacts/alchemy-llvm-arm64 `
  --ffmpeg C:/tools/mac/ffmpeg --ffprobe C:/tools/mac/ffprobe
```

## Compare the same ARM64 guest

Use the universal macOS Ninja executable and an intact macOS CMake.app bundle.
Copy the **same bytes** to each host, including the packaged SDK's `usr/include`
tree. Run from a writable scratch directory with host Python. If using a
Darling prefix, expose that directory and the tools under `/Volumes/SystemRoot`.
The runner constructs those guest paths from the absolute Linux paths.

Use `--arch arm64` on Windows with Alchemy FX. The Alchemy runner disables
automatic runtime discovery and clears the inherited `ALCHEMY_RUNTIME_DIR`
so only the supplied runtime directories contribute packs. Repeat `--runtime`
in lookup order. The runner records the SHA-256 of each top-level dylib
outside the timed interval. Two Alchemy builds must use matching libraries
and directory order. For Alchemy, Scion and Darling,
an explicit architecture selects a private copy of that Mach-O slice, preserving
its exact bytes. The harness verifies the thin executable header and rejects
missing, duplicate or malformed slices. The temporary tools retain CMake's
adjacent `share` directory and the `cmake` sibling needed by CTest and CPack.
The original bundle remains untouched.

```powershell
python.exe -I C:/dev/transmute/scripts/apps-wave/compare_macos_tools.py run `
  --alchemy C:/dev/transmute/build-fx/Release/alchemy-fx.exe `
  --runtime C:/dev/transmute/artifacts/alchemy-llvm-arm64 `
  --runtime C:/dev/transmute/artifacts/alchemy-libxml2-arm64 `
  --runtime C:/dev/transmute/artifacts/alchemy-libcurl-arm64 `
  --ninja C:/bench/ninja --cmake-bin C:/bench/CMake.app/Contents/bin `
  --headers C:/bench/include --arch arm64 --runs 3 --out alchemy-arm64.json
```

On Apple Silicon, use native arm64 Python and the same original signed
executables. The timed launch is `/usr/bin/arch -arm64 <original> ...`.
The runner does not re-sign the bundle or bypass macOS execution policy.
It rejects Intel macOS, a translated x86_64 Python and other host operating
systems for `--native`. Copy both reports to one machine to compare.

```sh
python3 -I /bench/compare_macos_tools.py run \
  --native --ninja /bench/ninja --cmake-bin /bench/CMake.app/Contents/bin \
  --headers /bench/include --runs 3 --out native-arm64.json
python3 -I /bench/compare_macos_tools.py compare alchemy-arm64.json native-arm64.json
```

## Test another engine or architecture

On Windows, pass the path to the [Scion CLI](https://github.com/inigo99/scion/releases)
from an extracted release. Keep its bundled files together. Use the same
tools, headers, architecture and CPU affinity as the Alchemy run.

```powershell
python.exe -I C:/dev/transmute/scripts/apps-wave/compare_macos_tools.py run `
  --scion C:/bench/scion/scion.exe `
  --ninja C:/bench/ninja --cmake-bin C:/bench/CMake.app/Contents/bin `
  --headers C:/bench/include --arch arm64 --runs 3 --out scion-arm64.json
python.exe -I C:/dev/transmute/scripts/apps-wave/compare_macos_tools.py compare alchemy-arm64.json scion-arm64.json
```

The runner clears `SCION_ARCH` for the child process. Select `--arch x86_64`
in a separate run to measure Scion's Intel path. An Intel result on an x64
host answers a different question from the cost of translating ARM64.

Request the same architecture from Darling where supported. The launcher
must actually run the selected executable. If the guest ISA is unavailable,
the runner reports the launch failure and cannot produce a speed comparison
for that case. An explicit `--arch x86_64` also works as a capability check.
Selecting an Intel slice cannot add Intel execution support to Alchemy FX.

```sh
python3 -I /bench/compare_macos_tools.py run \
  --darling /usr/bin/darling --ninja /bench/ninja \
  --cmake-bin /bench/CMake.app/Contents/bin --headers /bench/include \
  --arch arm64 --runs 3 --out darling-arm64.json
python3 -I /bench/compare_macos_tools.py compare alchemy-arm64.json darling-arm64.json
```

Omit `--arch` with Alchemy, Scion or Darling to leave universal selection to the
launcher. These reports record `launcher-default` because the runner cannot
confirm which slice ran. To compare different architectures, launcher defaults
or older reports without slice information, explicitly request an application-level
comparison. This still checks the original executable hashes and workload.

```sh
python3 -I /bench/compare_macos_tools.py compare --allow-cross-isa alchemy-arm64.json darling-x86_64.json
```

## Compare two builds of one engine

Run the same workload twice on the same host with the same runtime directory.
Use `--arch arm64 --label before --out before.json` with the first Alchemy
executable and `--arch arm64 --label after --out after.json` with the second.
Then run the comparison in baseline-first order.

```sh
python3 -I /bench/compare_macos_tools.py compare before.json after.json
```

Each run hashes the launcher executable before timing. A comparison of two
builds requires distinct launcher SHA-256 hashes, the same explicitly selected
guest architecture and matching inputs and slices. The `--allow-cross-isa`
flag applies only to different engines. Labels are optional and the table
uses abbreviated hashes when the labels are missing or identical. The hashes
identify the launcher file only. Keep its dependencies and host conditions
consistent for a before-and-after measurement.

## Timing and validation

For a quick check, add `--cases ninja cmake --max-headers 32 --runs 1` on both
hosts. The header limit takes a deterministic prefix sorted by relative path.
Any subset of the four cases works. A Ninja-only run needs no `--cmake-bin`
and CMake-only runs need no `--ninja`. Increase the header count to see how
elapsed time changes as the workload grows.

Each tool gets one verified warmup and three measured launches by default.
Timing starts before spawning the launcher and stops when it exits. Verification
and fixture preparation are outside the timer. Reports include host OS and
architecture, guest selection, original and selected executable SHA-256 hashes,
a digest of header names, contents, generated fixtures and arguments, warmup
and individual times, and a diagnostic for failures. A blocking process wait
records completion without periodic timeout polling.

The default comparison requires matching inputs, case sets, original executables,
guest architecture and selected slice hashes. A failed case has no median and
returns a nonzero exit code from both `run` and `compare`. An invalid input,
such as a missing slice, stops setup before timing. Run the lightweight harness
tests with `python3 -I -B tests/test_compare_macos_tools.py`.

## Alchemy FX startup measurements on 2026-12-12

Both Windows Release builds ran the same ARM64 slices of Ninja 1.13.2 and
CMake 4.4.5 (including CTest and CPack), the same Alchemy LLVM runtime and
the same 313 headers. The workload digest was
`20c8ba90c68c0bb024c79f6a218fe6ff0cd37a2861a2226ee6e27e5bd50e29b9`.
The local launchers had SHA-256 prefixes `4bed33092f7d` before and
`9c3926015172` after. These measurements cover the combined startup changes.

On an Intel Core i7-1355U running Windows 11, each batch ran from a fresh
PowerShell process with its affinity set before starting the runner. For
this laptop the masks were 4 (logical CPU 2, P-core) and 64 (logical CPU 6,
E-core). Check the topology before reusing those masks on another machine.

```powershell
# In a disposable shell, set one mask and then run both builds with that mask.
[System.Diagnostics.Process]::GetCurrentProcess().ProcessorAffinity = [IntPtr]4
```

For each core we ran one batch per build, then repeated in reverse order.
Each tool had one verified warmup per batch. These are medians of all timed
launches per build, ten on the P-core (`--runs 5`) and six on the E-core
(`--runs 3`). Profiling was disabled. Every output passed validation.

| End-to-end median, ms | P-core before | P-core after | E-core before | E-core after |
|---|---:|---:|---:|---:|
| Ninja command plan | 512.0 | 264.6 | 675.1 | 355.5 |
| CMake SHA-256 | 654.8 | 406.4 | 947.2 | 634.7 |
| CTest discovery | 942.1 | 661.2 | 1,273.9 | 1,101.0 |
| CPack ZIP | 2,763.2 | 2,730.5 | 4,622.9 | 4,626.9 |

Ninja and CMake got faster in both orders on both core types. CTest improved
on the P-core. Its E-core results were less consistent, with one batch slightly
slower. CPack was effectively unchanged on both cores. Individual E-core
ZIP runs varied from 3.6 to 10.3 seconds.

A separate `ALCHEMY_PERF=1` check of Ninja `--version` registered 4,066
synthetic calls by default and 24,759 with `ALCHEMY_EAGER_FRAMEWORKS=1` on
the same optimized build. See [command-line startup](ALCHEMY_PROVIDERS.md#command-line-startup)
for eligibility and fallback rules.

In a separate profiled CPack ZIP run, the guest reached `main` at 214 ms,
called `dlsym` at 296 ms and finished installing the deferred frameworks
at 469 ms. The exit report began at 2,714 ms. Most elapsed time remained
after framework setup. The run included 5,180 `stat` and 2,550 `lstat`
calls. Call counts alone cannot attribute that time to filesystem work.
These launch times do not measure native Apple Silicon throughput or the
isolated cost of instruction translation.

## Historical application-level measurements on 2026-12-12

The host was an Intel Core i7-1355U laptop. Alchemy FX ran the ARM64 slice
on Windows with the Alchemy LLVM runtime. [Darling v0.1.20260608](https://github.com/darlinghq/darling/releases/tag/v0.1.20260608)
ran the x86_64 slice in a rootless Ubuntu WSL2 sandbox using a persistent
prefix, no overlay filesystem and a Linux scratch directory. The tools were
Ninja 1.13.2 and CMake 4.4.5, including its CTest and CPack. The packaged SDK
had 313 headers. Both reports matched on the four binary hashes and the input
digest `20c8ba90c68c0bb024c79f6a218fe6ff0cd37a2861a2226ee6e27e5bd50e29b9`.

| Median of three verified launches | Alchemy FX | Darling |
|---|---:|---:|
| Ninja command plan | 474.9 ms | 176.9 ms |
| CMake SHA-256 | 650.1 ms | 228.4 ms |
| CTest discovery | 924.2 ms | 321.6 ms |
| CPack ZIP | 3,117.4 ms | Warmup timed out at 60 s |

Under Alchemy, CPack needed the legacy Carbon language and region lookup
and a read-only `copyfile` metadata check with a null destination. The locale
table is a subset. The filesystem checks guest extended attributes and
exposes no extended ACLs. The archive test covers ordinary header files.

Under Darling, a separate `--trace-expand` run last reported
`CMakeDetermineSystem.cmake` invoking `/usr/bin/uname -r` with
`execute_process`. The trace identifies where progress stopped in this
sandbox. It does not establish a general Darling defect.

## Scope

This measures elapsed launch plus work, including the launcher, guest runtime
and filesystem. The same universal file can select different CPU slices.
Host OS, filesystem, virtualization and persistent services all influence the
results. Matching ARM64 slices on an Intel laptop and an Apple Silicon Mac
still compares two physical CPUs. A percentage of native speed or an estimate
of translation overhead requires a suitable baseline on the same hardware.
These four workloads cannot establish general
application compatibility or GUI performance.
