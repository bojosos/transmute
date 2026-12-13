# Translator and operating-system boundaries

Transmute and Alchemy share an in-house ARM64 execution stack.

* **fx** (`src/fx/`, [FX_ENGINE.md](FX_ENGINE.md)) is the production
  ARM64-to-x64 translator. It maps guest virtual addresses 1:1 with host
  virtual addresses, runs guest threads as native host threads, JIT-compiles
  regions with tier-0 and optimizing tier-2 code generation, reclaims
  invalidated arena chunks, and persists verified per-module translations
  (`.fxc`/`.fxj`/`.fxa`) with optional background AOT.
* **Reference interpreter** (`src/a64.cpp`) stays as an independent
  correctness oracle for differential testing and as a one-instruction fallback.
  The legacy checked-memory engine (`transmute` / `alchemy`) also keeps an
  opt-in Windows-only x64 block JIT (`src/jit_x64_windows.cpp`) for small
  headless regression tests.
* **Intel Mach-O interpreter** ([`alchemy-x64`](../src/alchemy/macho_x64.cpp))
  runs a subset of x86-64 macOS programs against the checked memory backend.
  It selects the Intel slice of a universal binary. The ARM64 launchers
  continue to select the ARM64 slice.

## Core engine contracts

Both the Windows (Transmute) and macOS (Alchemy) personalities sit on four
format-neutral contracts:

1. **Guest CPU state:** A64 integer and SIMD/FP registers, PC, SP, NZCV,
   FPCR/FPSR, thread-local registers, and negotiated ISA features.
2. **Guest address space:** mapped pages, permissions, atomic operations,
   memory faults, shared/aliased mappings, copy-on-write file views, and
   self-modifying-code invalidation (via write-protected translated pages and
   explicit icache flushes).
3. **Execution events:** calls into imported libraries or host providers,
   system calls, exceptions/faults, host-to-guest callbacks, and thread
   transitions use typed boundaries. Win32 imports can use generated
   thunks. Alchemy registers synthetic guest entry points for Darwin
   providers and can install native fast paths for selected calls.
4. **Translation cache:** guest module identity (PE headers or Mach-O
   `LC_UUID`), module-relative offsets, translator fingerprint/ABI version,
   guest ISA policy, and host CPU features key reusable relocatable
   translations. Writes to executable pages invalidate overlapping regions
   before reuse.

## Engine host seams (`src/fx/host/`)

fx isolates its host OS dependencies behind compile-time seams in
`src/fx/host/` ([FX_HOST_SEAMS.md](FX_HOST_SEAMS.md)), selected by
`TRANSMUTE_FX_HOST` (`win32` or `linux`) with inline hot paths and no virtual
dispatch:

* **Windows (`src/fx/host/win32/`):** VEH fault handling, SEH guarded memory
  access, `VirtualAlloc2` / `MapViewOfFile3` placeholders and views, Win64
  unwind tables, SRW locks, and QPC timing.
* **Linux (`src/fx/host/linux/`):** `sigaction` fault handling on an alternate
  signal stack, `sigsetjmp` guarded access, `mmap`/`memfd`/`PROCMAP_QUERY`
  address-space management, DWARF `.eh_frame` unwind registration, futex locks,
  and pthreads.
* **Generated calling convention:** translated code uses the Win64 convention
  on every host; on System V hosts `FX_GENERATED_ABI` (`ms_abi`) bridges C++
  helpers, callbacks, and entry stubs without duplicating code generation.

## Operating-system personalities

### Windows personality (Transmute)

The Windows personality is Windows-host only by nature: it runs ARM64 Windows
PE32+ executables and DLLs on x64 Windows by binding system DLL imports to the
host's own Win32 libraries.

* **Production path (`transmute-fx`, `src/fx/loader/`, `src/fx/abi/`,
  `src/fx/seh/`):** maps PE images as host sections, handles relocations, API
  sets, TLS and `DllMain` lifecycle, unwinds and dispatches ARM64 SEH, and
  binds native x64 DLL imports through signature-driven thunks generated from
  Windows SDK headers (`tools/sigdb/sigdb.py`).
* **Reference path (`transmute`, `src/pe_image.cpp`, `src/guest_process.cpp`,
  `src/win32_bridge.cpp`):** checked-memory PE loader and explicit Win32/CRT
  bridges used for deterministic unit and differential tests.

### macOS personality (Alchemy)

Alchemy runs ARM64 macOS (Mach-O) applications on x64 Windows and x64 Linux
without Apple code, Apple SDKs, or macOS system libraries
([ALCHEMY.md](ALCHEMY.md), [ALCHEMY_PROVIDERS.md](ALCHEMY_PROVIDERS.md)):

```text
guest Mach-O -> loader / dyld (macho, module_loader) -> exports
                                                          |
   macOS layer: src/alchemy/darwin/<framework>/           |  Darwin semantics only
                                                          v
   host API:    include/alchemy/host/*.hpp                host-neutral calls
                                                          |
   backends:    src/alchemy/host/{win32,linux,null}/      the only OS code
```

* **Loader and runtime core (`src/alchemy/`):** Mach-O and universal binary
  loading, chained fixups and classic binds, `@rpath`/reexports/weak imports,
  `dlopen`/`dlsym`, Objective-C runtime and metadata, bundle installation, and
  provenance-verified guest runtime libraries ([runtime sources](../runtime/README.md),
  [ALCHEMY_OSS_RUNTIMES.md](ALCHEMY_OSS_RUNTIMES.md)).
  [Process handling](ALCHEMY_PROCESS.md) covers launch, fork and exec,
  descriptor inheritance, signal delivery and the limits of child isolation.
* **Darwin providers (`src/alchemy/darwin/<framework>/`):** one directory per
  macOS framework or system library, implementing Darwin ABI layouts, errno /
  `kern_return_t` / `OSStatus` semantics, and framework behavior strictly over
  `include/alchemy/host/`. Every export, class, and native method has a single
  owner enforced by `alchemy_gui_registration_audit`.
* **Host backends (`src/alchemy/host/`):** selected at compile time with
  `ALCHEMY_HOST=win32|linux|null`. The `null` backend compiles the entire macOS
  layer with poisoned OS headers. `alchemy_host_boundary` checks OS includes
  outside the backends against the [remaining PE exceptions](../scripts/host_boundary_allow.txt).
* **Graphics and media:** Metal translates to host Vulkan (`vulkan-1.dll` /
  `libvulkan.so.1`) using an in-house MSL-to-SPIR-V compiler
  (`src/alchemy/darwin/msl/`) and an optional runtime-loaded AIR translator
  (`external/m2v-capi/`); OpenGL runs over WGL (Windows) or EGL (Linux);
  Quartz 2D, CoreText, ImageIO, audio, MIDI, cameras, and media codecs sit
  behind `include/alchemy/host/`.

Kernel extensions, hardware drivers, and OS boot are outside the scope of both
user-space compatibility runtimes.
