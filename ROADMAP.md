# Transmute and Alchemy implementation roadmap

Transmute aims to run ARM64 Windows applications on x64 Windows through one
command such as `transmute-fx app_arm64.exe`, including installation, launch,
updating, repair, and removal for certified applications. Alchemy builds an
independent macOS ARM64 application compatibility layer over the same fx
execution engine on x64 Windows and x64 Linux.

## Current state

### Execution engine (fx) and reference oracle

* **fx** ([docs/FX_ENGINE.md](docs/FX_ENGINE.md)) is the production ARM64-to-x64
  translator: direct guest VA == host VA memory, native host threading, tier-0
  and optimizing tier-2 translation, exact NZCV flags with raw-form exits and
  skip links, call inlining, table shadows, code-arena reclamation, persistent
  `.fxc`/`.fxj`/`.fxa` caches, and background AOT.
* **Reference interpreter** (`src/a64.cpp`) stays as the differential
  correctness oracle and one-instruction fallback.
* **Host seams** (`src/fx/host/`, [docs/FX_HOST_SEAMS.md](docs/FX_HOST_SEAMS.md))
  support both Win32 (`src/fx/host/win32/`) and Linux (`src/fx/host/linux/`,
  including `sigaction` faults, `PROCMAP_QUERY` VM queries, and DWARF
  `.eh_frame` unwind registration).

### Transmute (ARM64 Windows PE on x64 Windows)

* Loads ARM64 PE32+ executables and DLLs with relocations, imports, API sets,
  static/dynamic TLS, `DllMain` lifecycle, ARM64 SEH unwinding/dispatch, and
  native Win32/CRT import thunks generated from Windows SDK signatures
  (`tools/sigdb/sigdb.py`).
* **Blender 4.5.14 LTS (Windows ARM64)** runs interactively under
  `transmute-fx` on both OpenGL and Vulkan at near-native viewport frame rates,
  passes all 27 checks of the feature probe, and renders Cycles Classroom
  frames matching native x64 output ([docs/BLENDER_GUI.md](docs/BLENDER_GUI.md),
  [docs/FX_CLASSROOM_PROFILE.md](docs/FX_CLASSROOM_PROFILE.md)).
* Parent-to-child ARM64 process execution works under `transmute-fx`; full
  Windows installer/MSI orchestration remains open.

### Alchemy (ARM64 macOS Mach-O on x64 Windows and x64 Linux)

* **Loader and Darwin runtime** ([docs/ALCHEMY.md](docs/ALCHEMY.md),
  [docs/ALCHEMY_PROVIDERS.md](docs/ALCHEMY_PROVIDERS.md)): Mach-O/universal
  binary loading, chained fixups and classic binds, `@rpath`/reexports/weak
  imports, `dlopen`/`dlsym`, child processes (`fork`/`exec`/`posix_spawn`,
  pseudo-terminals, session `launchd`), Mach IPC and cross-process IOSurfaces,
  Objective-C runtime, CoreFoundation, Foundation, AppKit, Quartz 2D, CoreText,
  ImageIO, QuartzCore, Metal-on-Vulkan + MSL-to-SPIR-V compiler, OpenGL
  (WGL/EGL), OpenAL, CoreAudio/CoreMIDI/AVFoundation/VideoToolbox, Security,
  and CFNetwork/Bonjour.
* **Host abstraction** (`include/alchemy/host/`): strict boundary enforced by
  `alchemy_host_boundary` and verified by the `ALCHEMY_HOST=null` poison-header
  build. Both `win32` and `linux` backends are implemented and run in CI
  ([docs/ALCHEMY_HOST_LINUX.md](docs/ALCHEMY_HOST_LINUX.md)).
* **Guest runtimes** (built locally into `artifacts/` with provenance checks):
  LLVM libc++/libc++abi/libunwind, Swift 6.2 stdlib/Concurrency/Combine/SwiftUI
  overlays ([docs/ALCHEMY_SWIFT.md](docs/ALCHEMY_SWIFT.md)), Expat, libxml2,
  libxslt/libexslt, libcurl, libffi, SQLite, and ICU
  ([runtime/README.md](runtime/README.md),
  [docs/ALCHEMY_OSS_RUNTIMES.md](docs/ALCHEMY_OSS_RUNTIMES.md)).
* **Guest processes** support spawn, exec and a fork–exec worker. FX selects
  [process-mode fork](docs/ALCHEMY_PROCESS.md#fork-and-vfork) by default for
  eligible ARM64 programs that directly import `fork` or `forkpty` (including
  `libobjc` binaries and incidental `Foundation` links that only reference
  `NSObject`, calling `prepare_process_fork`). It preserves private and shared
  mappings within a bounded snapshot and requires matching addresses.
* **Development tools** include a [staged ARM64 SDK](docs/ALCHEMY.md#alchemy-sdk)
  with generated `.tbd` files and a separate [Intel Mach-O interpreter](docs/ALCHEMY.md#intel-mac-executables)
  for small x86_64 programs.
* **Demonstrated workflows** cover Google Chrome 155 (windowed,
  multi-process, V8 JIT, SwiftShader WebGL and Dawn/ANGLE Metal, AV1), Visual
  Studio Code 1.142 (TypeScript editor, ripgrep, `node-pty` terminals),
  Blender 4.5 (windowed Metal and headless Cycles), QLab 5 (welcome window),
  LLVM/clang, and bundled CPython 3.11 with NumPy.
* **CI and conformance** include Windows core and FX builds, Linux headless
  and Xvfb checks, a null host boundary check and regression gates for
  [six upstream suites](scripts/conformance/README.md). The [CI workflow](.github/workflows/ci.yml)
  defines the selections. [Native macOS runs](.github/workflows/conformance-macos.yml)
  provide a separate reference.

## Remaining milestones

### 1. Execution engine (fx)

* Close remaining performance gaps on branchy/compiler-like workloads, host
  calls (`libc_calls`), indirect calls, and RET flag stores
  ([docs/FX_PERF_WAVE2.md](docs/FX_PERF_WAVE2.md),
  [docs/FX_FOLLOWUPS.md](docs/FX_FOLLOWUPS.md)).
* Revisit shared/mapped persistent cache code in multi-process trees to lower
  per-process memory further ([docs/ALCHEMY_MEMORY.md](docs/ALCHEMY_MEMORY.md)).
* Add SVE/SVE2 vectors and predicates and report additional CPU feature bits
  once translator and oracle coverage are complete.
* Address remaining fx follow-ups: nested callback MXCSR folding, Windows guest
  registry/WMI architecture identity, and Intel OpenGL driver-thread crash
  investigation.

### 2. Transmute (Windows ARM64)

* **Install and launch:** route installers, child processes and elevation
  through managed installation sessions; adapt an MSI engine as a private x64
  component running ARM64 custom actions in Transmute workers; register
  launchers for shortcuts, file associations, repair, upgrade, and uninstall.
* **Acceptance suite:** certify installation and normal workflows for ARM64
  builds of 7-Zip, Python, Node.js, .NET, VS Code, SQLite, FFmpeg, and
  D3D11/D3D12/OpenGL/Vulkan workloads, targeting >=80% CPU and >=90% GPU-bound
  throughput against native x64 on the same machine.
* Note: ARM64 kernel drivers cannot run in an x64 Windows kernel; MSIX/Store
  package identity is a separate later track.

### 3. Alchemy (macOS ARM64)

* **Process isolation** needs broader mapping and thread support, reconstruction
  of framework state, and a way to avoid eagerly copying large private ranges.
  Child stop and resume work at cooperative boundaries. CPU-bound guests,
  automatic `SIGCHLD` delivery and cross-process signal handlers need work.
* **Linux host completion** ([docs/ALCHEMY_HOST_LINUX.md](docs/ALCHEMY_HOST_LINUX.md)):
  case-insensitive lookups under the Alchemy root and any remaining desktop
  edge cases beyond the existing Wayland and X11/XCB backends.
* **Provider cleanup & depth:** merge the legacy shared provider kits into a
  single helper ([docs/ALCHEMY_REFACTOR_FOLLOWUPS.md](docs/ALCHEMY_REFACTOR_FOLLOWUPS.md)),
  raise pass rates across the six conformance suites, and close remaining
  window geometry, Media/CoreVideo, and desktop integration gaps across Chrome,
  VS Code, Firefox, VLC, QLab, and SwiftUI apps.
* **Toolchain and self-hosting** ([docs/ALCHEMY_TOOLCHAIN_PLAN.md](docs/ALCHEMY_TOOLCHAIN_PLAN.md)):
  verify more SDK declarations against runtime behavior and native ABI results,
  broaden real-source builds, bootstrap LLVM under Alchemy and validate outputs
  on ARM64 macOS.

Windows ARM64 and macOS ARM64 keep independent compatibility and performance
gates; OS boot and kernel drivers remain outside this user-space runtime.
