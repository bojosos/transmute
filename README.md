# Transmute and Alchemy

**Transmute** runs ARM64 Windows (PE) programs on x64 Windows. **Alchemy** is a
macOS application compatibility layer on top of the same engine: it runs ARM64
macOS (Mach-O) applications on x64 Windows and x64 Linux, in the spirit of Wine.
Alchemy is implemented independently. It contains no Apple code, and it uses no
Apple SDKs or binaries and no reverse engineering. Its Darwin, Objective-C and
framework behavior is written from public documentation and observed program
behavior.

Both run guest code on **fx**, an in-house ARM64-to-x64 translator. fx JITs
regions into native x64 code with a persistent translation cache and optional
AOT, with guest addresses equal to host addresses and guest threads running as
host threads ([FX_ENGINE.md](docs/FX_ENGINE.md)).

## Status

This is early, experimental work. What runs today on x64 Windows and x64 Linux
([Linux host status](docs/ALCHEMY_HOST_LINUX.md)):

* **Google Chrome 155 for macOS (arm64)**, windowed and multi-process with V8's
  JIT, loads real web sites on Windows (20+ public sites, WebGL on SwiftShader
  and AV1 decode; [Chrome audit](docs/ALCHEMY_CHROME_AUDIT.md)) and on Linux
  (software compositor, SwiftShader WebGL 2, and Skia Graphite / Dawn Metal +
  ANGLE Metal on Vulkan lavapipe with `libm2v_capi.so`).
* **Visual Studio Code 1.142 (Electron)** opens folders and editors with syntax
  highlighting, runs ripgrep search, and drives integrated `node-pty` terminals
  on both Windows and Linux ([VS Code](docs/ALCHEMY_VSCODE.md)).
* **Blender 4.5**, both macOS arm64 (windowed Metal-on-Vulkan and headless
  Cycles, under Alchemy on Windows and Linux) and Windows ARM64 (GUI OpenGL and
  Vulkan, plus Cycles Classroom, under Transmute on Windows).
* **QLab 5** reaches its welcome window on Windows and Linux, **LLVM/clang**
  compiles objects, and **CPython 3.11** with NumPy runs scripts.
* **Conformance suites:** six open-source suites (Open POSIX, musl libc-test,
  Apple Libc, libpthread, libdispatch, objc4) run continuously in CI on both
  Windows and Linux against real macOS ground-truth baselines
  ([scripts/conformance/README.md](scripts/conformance/README.md)).

Speed is below native on browser workloads, though fx reaches about 1.11× native
geomean on the `fxbench` micro-suite with exact NZCV flags by default
([FX_PERF_WAVE2.md](docs/FX_PERF_WAVE2.md)) and reclaims dead JIT arena chunks
([ALCHEMY_MEMORY.md](docs/ALCHEMY_MEMORY.md)). Many APIs are partial;
unsupported ones stop with an explicit diagnostic instead of guessing.

## Build

### Windows (x64)

You need Windows 10 or later (x64), Visual Studio 2022 with the C++ x64 tools and
its bundled Clang/LLVM, and CMake 3.24 or newer. The quickstart, the shared
compiler cache and the full option list are in
[docs/ALCHEMY_BUILD.md](docs/ALCHEMY_BUILD.md):

```powershell
. scripts/dev/build_env.ps1
cmake -S . -B build -G "Ninja Multi-Config" -DCMAKE_CONFIGURATION_TYPES=Release -DTRANSMUTE_WITH_FX=ON
cmake --build build --config Release -- -j 4
ctest --test-dir build -C Release -R "^alchemy_" -j 8 --output-on-failure
```

### Linux (x64)

Alchemy's Linux host backend (`ALCHEMY_HOST=linux`, built and tested in CI with
Clang 21 + LLD on Ubuntu 24.04; see [docs/ALCHEMY_HOST_LINUX.md](docs/ALCHEMY_HOST_LINUX.md)
and [.github/workflows/ci.yml](.github/workflows/ci.yml) for the `-dev`
packages):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_LINKER_TYPE=LLD \
  -DTRANSMUTE_WITH_FX=ON -DALCHEMY_HOST=linux
cmake --build build --target alchemy-fx
```

The guest LLVM, Swift, Expat and vendored `/usr/lib` runtimes
([docs/ALCHEMY_OSS_RUNTIMES.md](docs/ALCHEMY_OSS_RUNTIMES.md)) and installed
application roots live in the git-ignored `artifacts/` directory. They are built
or installed locally by the scripts in `scripts/`, and the tests that need them
are skipped when they are absent. No application binaries are part of this
repository.

## Documentation

* [docs/](docs/README.md): index of design notes, subsystem docs, audits and measurements.
* [ROADMAP.md](ROADMAP.md): current state and remaining milestones.
* [docs/TRANSMUTE.md](docs/TRANSMUTE.md) and [docs/ALCHEMY.md](docs/ALCHEMY.md):
  using the two runtimes.

## License

MIT; see [LICENSE](LICENSE). The exception is `external/m2v-capi/`, a C ABI over
the metal2vulkan translator that builds a separate, optional shared library
(`m2v_capi.dll` on Windows, `libm2v_capi.so` on Linux): it is LGPL-3.0-or-later
(its own `COPYING.LESSER` and `COPYING`), and Alchemy only loads it at run time.
Third-party components and the tools the build uses are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
