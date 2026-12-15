# Building Alchemy: Windows (Ninja + sccache) and Linux (Clang + ccache)

On Windows, Ninja with an optional shared `sccache` lets multiple worktrees
compile nearly the same sources once and reuse object cache hits across builds.
It is opt-in: without `TRANSMUTE_COMPILER_CACHE`, the plain Visual Studio
generator (`/MP` and `/Zi`) works as well ([TRANSMUTE.md](TRANSMUTE.md)).
For Linux x64 builds (`ALCHEMY_HOST=linux`), see [Linux (x64)](#linux-x64) below.

## One-time setup (per machine)

* **sccache** is optional. For a cached build, put `sccache.exe` in the main checkout's
  ignored `artifacts/tools/sccache/` directory, add it to `PATH`, or pass
  `-DTRANSMUTE_SCCACHE=<absolute-path-to-sccache.exe>` at configure time.
  * Version 0.18.0 came from the official GitHub release
    (`sccache-v0.18.0-x86_64-pc-windows-msvc.zip`, SHA-256
    `8965c74d5e8a225244f741e18ad2f3f504f48228dc1bac948fc22761a348363d`).
  * For a build without sccache, omit `-DTRANSMUTE_COMPILER_CACHE=ON` in a new build tree.
* **Ninja:** the copy Visual Studio ships, `Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja`.
  `build_env.ps1` puts it on PATH.
* **The cache:** `C:\dev\sccache-cache`, capped at 20 GB. Override it with
  `TRANSMUTE_SCCACHE_CACHE`.

## Each PowerShell session that builds

```powershell
. ./scripts/dev/build_env.ps1      # VS x64 environment, Ninja, sccache settings for this checkout
```

Run the commands from the repository root. Ninja calls `cl.exe` directly, so
configure and build in the same x64 developer environment. Dot-source the
script again when starting a fresh PowerShell session.

## Configure (once per build directory)

```powershell
cmake -S . -B build -G "Ninja Multi-Config" -DCMAKE_CONFIGURATION_TYPES=Release `
  -DTRANSMUTE_COMPILER_CACHE=ON -DTRANSMUTE_WITH_FX=ON
```

* "Ninja Multi-Config" keeps the outputs in `build\Release\`, as with the Visual Studio
  generator. So `build\Release\alchemy-fx.exe`, `ctest -C Release` and the run scripts work
  unchanged.
* A build directory made by the Visual Studio generator can't switch generators. Use a new
  directory.

## Build

```powershell
cmake --build build --config Release --target alchemy-fx --parallel 2
```

* `--parallel` sets the build's job count. Share the machine's job budget across concurrent builds.
* The guest runtime targets (`alchemy_llvm_runtimes`,
  `alchemy_swift_runtime`, `alchemy_expat_runtime`, `alchemy_libxml2_runtime`,
  `alchemy_libxslt_runtime`, `alchemy_libcurl_runtime`, `alchemy_libffi_runtime`,
  `alchemy_sqlite_runtime`, `alchemy_icu_runtime`) write into `artifacts/` by default.
  If worktrees share those directories, run only one writer at a time.
* For the default sccache installation, run
  `& "$env:TRANSMUTE_SCCACHE_DIR\sccache.exe" --show-stats` to see this checkout's cache statistics.

## Check the ARM64 SDK on Windows

For a quick source check with Clang and Python 3, use a scratch directory.
This stages the headers, checks standalone imports and modules, then compiles
the guest programs. It does not need an engine or linker.

```powershell
python -I scripts/build_alchemy_sdk.py --build build --compile-only
```

With Clang, `ld64.lld`, Python 3 and testing enabled, build the executable and
the Mach-O fixture used to enumerate providers. Run both the source checks and
the staged SDK checks, or see the [toolchain plan](ALCHEMY_TOOLCHAIN_PLAN.md)
to keep a copy of the SDK.

```powershell
cmake --build build --config Release --target alchemy-fx alchemy_personality_fixtures --parallel 2
ctest --test-dir build -C Release -R '^alchemy_sdk(_staged)?$' --output-on-failure --no-tests=error
```

## How sharing works

* **Base directories.** sccache hashes the preprocessed source and the arguments, and both
  contain absolute paths. `SCCACHE_BASEDIRS` strips the checkout root from both, so the same
  source in two worktrees hashes the same.
* **One server per checkout.** The base directory is a server setting, read when the server
  starts, and worktrees come and go. So `build_env.ps1` gives each checkout its own server port,
  derived from its root path. All the servers share the one cache directory.
* **Header dependencies.** On a cache hit sccache replays the `/showIncludes` notes of the
  compile that filled the cache, and those name that compile's checkout. Ninja records them as
  the object's header dependencies, so on its own, a header change in this checkout (an edit, a
  merge or a branch switch) would not rebuild the objects that include it, and the binary would
  mix two layouts of one structure. The launcher is therefore `tools/sccache_shim.cpp`, which
  CMake builds at configure time into `<build>\tools\sccache_shim.exe`.
  * It runs sccache and rewrites each include note naming a file in another checkout (a
    directory holding `.git`) to the same file in this one, when that file exists.
  * It leaves a generated header in another checkout's build directory as it is, unless this
    build directory has the same name.
  * A build directory configured before the shim existed keeps the wrong dependencies until it
    is reconfigured and its `.ninja_deps` is deleted once. Deleting it sends every object back
    through the cache, where unchanged objects are hits.
* **Debug information.** The fx components use `/Z7` with the cache, which embeds the debug
  information in the objects, instead of `/Zi`. sccache can't cache objects that write a
  shared PDB. Executables still get a PDB at link time (`/DEBUG`).

## Measured (2026-10-18)

`alchemy-fx` (529 compiles), `-j 4`, on a loaded machine with five or six other builds running:

| Build | Wall time | sccache |
| --- | --- | --- |
| First, cold (fills the cache) | 42.3 min | 0 hits / 529 misses |
| Same commit, a different worktree | 2.9 min | 529 hits / 0 misses |

* **The cache is small:** 72 MiB for one full set of objects.
* **The cache-built binary works:** Chrome strict headless `--dump-dom` with it exits 0 with
  `data-js="ran"`.
* **The executables differ only in the link timestamp.**

## Linux (x64)

The [CI workflow](../.github/workflows/ci.yml) lists the Ubuntu 24.04
dependencies for the Linux host and the poison-header boundary build
(`ALCHEMY_HOST=null`). For the Linux host, point CMake at the same Clang 21
installation for both host code and ARM64 Mach-O fixtures.

```sh
llvm=/usr/lib/llvm-21/bin
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=$llvm/clang -DCMAKE_CXX_COMPILER=$llvm/clang++ -DCMAKE_LINKER_TYPE=LLD \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DALCHEMY_CLANG=$llvm/clang -DALCHEMY_LD64_LLD=$llvm/ld64.lld \
  -DTRANSMUTE_WITH_FX=ON -DALCHEMY_HOST=linux
cmake --build build --target alchemy-fx
```

To build and run the full Linux CI test sets (headless and Xvfb GUI suites):

```sh
python3 scripts/ci/linux_ctest.py build build scripts/ci/linux_tests.txt
python3 scripts/ci/linux_ctest.py build build scripts/ci/linux_xvfb_tests.txt
python3 scripts/ci/linux_ctest.py test build scripts/ci/linux_tests.txt
xvfb-run -a -s "-screen 0 1280x800x24 -noreset" \
  python3 scripts/ci/linux_ctest.py test build scripts/ci/linux_xvfb_tests.txt
```

See [ALCHEMY_HOST_LINUX.md](ALCHEMY_HOST_LINUX.md) for host dependencies,
runtime details, and current Linux status.
