# Transmute and Alchemy

Transmute and Alchemy run user-space applications through translation and
host API bridges. Choose the runner by the executable you want to open.

| Guest program | Host | Runner |
| --- | --- | --- |
| Windows ARM64 PE | Windows x64 | [`transmute-fx`](docs/TRANSMUTE.md) |
| macOS ARM64 Mach-O or a universal binary with an ARM64 slice | Windows or Linux x64 | [`alchemy-fx`](docs/ALCHEMY.md) |
| Small Intel macOS x86_64 Mach-O programs | Windows or Linux x64 | [`alchemy-x64`](docs/ALCHEMY.md#intel-mac-executables), experimental interpreter |

The ARM64 runners use [FX](docs/FX_ENGINE.md), the project's ARM64-to-x64
translator. It compiles guest regions to native code, caches translations
and runs guest threads on host threads. Alchemy supplies its own Darwin
and framework implementations. The [Alchemy SDK](docs/ALCHEMY.md#alchemy-sdk)
uses project headers and generated link interfaces. Proprietary macOS
frameworks and the Apple SDK are not bundled.

## Status

Compatibility is experimental. The application reports cover particular
versions and workflows. Host capabilities differ, especially for graphics
and desktop integration. See the [Linux host notes](docs/ALCHEMY_HOST_LINUX.md).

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

Alchemy supports spawn and exec. FX uses a [separate process for fork](docs/ALCHEMY_PROCESS.md#fork-and-vfork)
by default for eligible ARM64 programs that directly import `fork` or `forkpty`
(including `libobjc` binaries and incidental `Foundation` links referencing only
`NSObject`). Other guests use a limited temporary worker.

The [conformance jobs](scripts/conformance/README.md) check regressions in
six upstream suites against recorded baselines. Pushes run the expected-pass
selection. [SDK checks](docs/ALCHEMY.md#alchemy-sdk) exercise compilation,
linking and specific guest behavior. Neither measures overall macOS coverage.
For performance, see the [workload measurements](docs/FX_HYBRID_PERFORMANCE.md)
and [historical microbenchmarks](docs/FX_PERF_WAVE2.md).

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
