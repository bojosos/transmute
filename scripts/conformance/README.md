# Conformance suites

The harness builds upstream tests as arm64 macOS programs. It runs them under
`alchemy-fx` and compares results with the checked-in [baselines](baseline/).
The [native macOS run](#ground-truth-on-real-macos) checks which tests also
pass on Apple hardware. A pass rate describes the selected tests and their
build settings. It cannot establish the fraction of the macOS SDK implemented.

| suite | upstream | licence | what it covers |
|---|---|---|---|
| `dispatch` | swift-corelibs-libdispatch `tests/` (swift-6.2-RELEASE) | Apache-2.0 | queues, groups, apply, timers, sources, I/O, data, semaphores |
| `libc_test` | musl libc-test (functional, regression, math) | MIT | libc functions, regressions, libm exact vectors and FP flags |
| `objc4` | objc4-951.7 `test/` | APSL-2.0 | the Objective-C runtime |
| `libc_apple` | Libc-1752.120.2 `tests/` | APSL-2.0 | Darwin libc's own expectations |
| `libpthread` | libpthread-539.100.4 `tests/` | APSL-2.0 | pthreads, TSD, cancellation, stacks, QoS |
| `posix` | Open POSIX Test Suite, LTP 20260930 | GPL-2.0 | POSIX interfaces: threads, signals, timers, semaphores, mmap |

## Rules

- Upstream sources are downloaded only from the official upstreams listed in `sources.json`. Each
  goes into its own new directory under `C:\dev\conformance\` (`<name>\<archive>`, `SHA256`,
  `SOURCE_URL`, `src\`), never into this repository. They are untrusted data.
- Pins are reproducible. Archives that a host generates from a tag or commit (GitHub tag archives)
  are pinned by a digest of their extracted content (`tree_sha256`), because their compressed bytes
  can change. libc-test is fetched with git at its pinned commit: repo.or.cz serves web snapshots
  only behind a bot check. LTP's uploaded release asset keeps a byte SHA-256.
  `fetch_sources.py --sources C:\dev\conformance --digest <name>` prints a source's content digest.
- GPL code (the Open POSIX suite) is never copied into this repository. It is built from the
  extracted release into the output directory, and `suites/posix.py` only names those paths.
- When built programs leave the machine (the public artifact of the macOS workflow), their source goes
  with them. `fetch_sources.py --copy-copyleft` adds the pinned archive and licence text of every
  source marked `ship_with_binaries` in `sources.json`. That covers Open POSIX (GPL-2.0) and Apple's
  objc4, Libc and libpthread tests (APSL-2.0).
- Translated runs use `alchemy-fx` with `ALCHEMY_GUI_CLOAK=1`,
  `ALCHEMY_GUI_NO_ACTIVATE=1`, `ALCHEMY_GUI_NO_CRASH_DIALOG=1` and `ALCHEMY_NETWORK=loopback`.
  Runs in the same output tree share a guest root (`out\root`).
  Output goes to `out\logs`. A timeout kills only the `alchemy-fx` process the
  runner started, together with its child processes.

## Usage

Run from the repository root with a [built engine](../../docs/ALCHEMY_BUILD.md).
These commands use the Windows defaults. On POSIX the harness defaults to
`~/conformance` for sources and `~/conformance/out` for results. If using a
different location, pass both `--sources` and `--out` to `conformance.py`.
For C++ and Objective-C unwinding, first build the guest LLVM libraries with
[`build_alchemy_llvm.ps1`](../build_alchemy_llvm.ps1). Use `-Fetch` for a new
checkout and pass `-Clang` if Visual Studio's LLVM is in another location.

```powershell
python -I scripts/conformance/fetch_sources.py --sources C:\dev\conformance
python -I scripts/conformance/build_sysroot.py --sources C:\dev\conformance --out C:\dev\conformance\out\sysroot
python -I scripts/conformance/conformance.py build all
python -I scripts/conformance/conformance.py run all --jobs 6
python -I scripts/conformance/conformance.py report all
```

`run <suite> --filter <regex>` merges a subset into any existing results.
Use a fresh output directory for an independent measurement. `report` exits
nonzero if a baseline pass stops passing or a baseline failure stops building.
`report <suite> --write-baseline` replaces that suite's TSV with the stored
results. Check for a complete run first, since a filtered run in a fresh
directory contains only the selected tests. Passing cases lose their old
failure notes. Review the diff before committing it.
The default `alchemy-fx` is `build\Release\alchemy-fx.exe` on Windows (falling back to
`build-fx` / `build-ninja`) and `build/alchemy-fx` on POSIX (falling back to `build-linux`).
`--alchemy` selects another. `repro <file.c>` builds one source against the sysroot and runs it the same way.

## In CI

The `conformance` (Windows) and `conformance-linux` (Ubuntu) jobs in `.github/workflows/ci.yml`
build the suites on hosted runners, run them under each platform's `alchemy-fx` and judge them
with `gate`:

```powershell
python -I scripts/conformance/conformance.py gate all --alchemy build\Release\alchemy-fx.exe --jobs 4 --tsv results.tsv
```

- A baseline `PASS` that fails at runtime three times in a row fails the gate.
  A required test that disappears from the inventory or unexpectedly skips
  also fails the gate. Explicit exclusions in `ci.tsv` and the selected
  `--filter` still apply. The gate rejects duplicate test names.
  A build error on a baseline `PASS` or `FAIL` is a regression immediately.
  CI skips and known-flaky cases are handled separately.
- A baseline-PASS test that fails and then passes on a rerun is reported as unstable, with a
  warning, and does not fail the job.
- A newly passing test prints "update the baseline" and does not fail the job.
- `ci.tsv` lists known-flaky tests and tests a hosted runner cannot run honestly. A flaky test runs
  once, with the shorter timeout `ci.tsv` gives it, and never decides the job. A skipped test is reported as skipped, with its
  reason, and never counts as a pass.
- Both hosts use one cached set of arm64 guest libraries built from pinned
  LLVM 19.1.5 with Alchemy's headers. The CI job builds libunwind, libc++abi,
  compiler builtins and libc++, and supplies libc++ headers for Objective-C++
  and dispatch. The link-only libc++ interface names `/usr/lib/libc++.1.dylib`.
  This keeps the Alchemy pack's private re-exports out of native executables.
  A linker error counts as a build failure. Passing an empty `--runtime-dir`
  to `gate` exercises the providers alone. Missing guest imports then count as
  run failures.
- Pushes and pull requests run `gate --quick`. It omits baseline `FAIL`,
  `XFAIL`, `BUILD` and `SKIP` cases unless they have build errors or a flaky rule.
  Wednesday and manual runs include the full selection, still applying CI rules.

The jobs publish summaries and upload a TSV plus `results/*.json` with each
test's output tail. The artifacts are `conformance-results` on Windows and
`conformance-results-linux` on Linux.

## Ground truth on real macOS

`.github/workflows/conformance-macos.yml` builds the suites on Windows with the
same [guest LLVM build](../../.github/workflows/guest-llvm.yml) as the translated
jobs. The native Apple Silicon runner uses the system libraries at those
install names (`run all --native`). The workflow runs by hand or weekly, and
never gates CI. For a read-only comparison, unpack its
`conformance-macos-results` artifact and the translated results from a
matching revision into separate directories. Run the following command
with the translated artifact directory as `--out`.

```
python -I scripts/conformance/conformance.py compare libc_apple --out <translated> --macos-results <native>\results --summary-only
python -I scripts/conformance/conformance.py compare objc4 --out <translated> --macos-results <native>\results --summary-only
```

The summary matches saved test names. Its denominator includes every native
pass. Missing, skipped and unbuilt translated cases remain gaps. Extra passes
on Alchemy appear separately. A quick or filtered run can leave large gaps.
Use full results from both systems to measure the overlap. This comparison
does not check binary identity or measure SDK or application coverage.

To reclassify the native results and update the tracked macOS tables, omit
`--summary-only`.

```
python -I scripts/conformance/conformance.py compare all --macos-results <artifact>\results
```

`compare` lists failures seen only under Alchemy, failures on both systems and
programs that pass only under Alchemy. Check differences in environment,
timeouts and test parameters before assigning a cause. It classifies the macOS results again
from their exit codes and output with the current harness, so an older run still reads correctly
after a harness fix. It also records the macOS status in
`baseline/macos/<suite>.tsv`. From then on, `report <suite> --write-baseline` marks a failure that also
fails on macOS as XFAIL.

## The sysroot

The harness uses a separate sysroot so that an incorrect constant in the
Alchemy SDK is less likely to mask the same bug in a provider.
[`build_sysroot.py`](build_sysroot.py) assembles `usr/include` from Apple's
open-source releases and the exceptions described below.

- xnu's `bsd/`, `osfmk/`, `libkern/`, `libsyscall/` and `EXTERNAL_HEADERS/` headers.
- Libc's `include/`, with `//Begin-Libc` blocks stripped as `strip-header.ed` does, and
  the map and set headers from `collections/PublicHeader/`.
- The XNU content-protection include path, libplatform's `platform/string.h` and
  libclosure's `Block_private.h` from the same pinned source releases.
- libpthread, libplatform, libmalloc, Libinfo, libclosure (`Block.h`), libdispatch and objc4's public
  headers.
- `Availability*.h` and `os/availability.h`, generated by AvailabilityVersions' own script.
- `sys/_symbol_aliasing.h` and `sys/_posix_availability.h`, generated after xnu's scripts.
- `unifdef.py`, a small unifdef that runs xnu's `DATA_UNIFDEF` set for macOS and Libc's feature set
  (it selects the MacOSX branches, so arm64 gets `__DARWIN_ONLY_UNIX_CONFORMANCE`).
- `mig_headers.py`, which writes the MIG user headers (`mach/task.h`, `mach/mach_port.h`, ...) from
  xnu's `.defs` files with MIG's user-side calling convention. MIG itself is not among the
  downloads.

Gaps and substitutes:

- Libm's last open-source release predates arm64. `math.h` is its unified Intel header, which
  declares the same C99 interface. `fenv.h` is `include/fenv.h`, written from AArch64's FPSR and FPCR
  bit layout.
- `TargetConditionals.h` belongs to no open-source project, and `dlfcn.h` is dyld's. Both come from
  Alchemy's `runtime/include`.
- [The test-only copyfile header](include/copyfile.h) declares the one descriptor copy operation
  the upstream `execvp` tests use. The signature and data flag follow the
  [open-source copyfile interface](https://github.com/apple-oss-distributions/copyfile/blob/main/copyfile.h).
- The usr/lib `.tbd` files are link-only interfaces with no exports. Programs link with
  `-undefined dynamic_lookup`, and Alchemy's providers supply every name at run time.

## Suite notes

- `libc_test` is built with `-D_DARWIN_C_SOURCE`, Darwin's equivalent of the `_GNU_SOURCE` and
  `_BSD_SOURCE` the tests ask for. It is also built with `-D_FORTIFY_SOURCE=0`: the suite checks libc
  behaviour, while the `__*_chk` entry points that optimized builds call are a separate finding.
- `objc4` follows `test.pl`. A test's output must be exactly `OK: <name>` or match `TEST_RUN_OUTPUT`,
  with no `BAD:` line. The configuration is MEM=arc unless the test allows only mrc
  or the test is `future` or `unload`. Their ARC branches skip the assertions.
  The driver checks the MRC `future` executable for an `objc_getFutureClass`
  import and the helper for a local class reference to `Sub1`. For `unload` it
  verifies the executable, bundle, three helper libraries and the missing
  weak superclass import. The macOS 11 MRC bundle link omits the upstream
  force-load of the legacy ARC compatibility archive. Swift tests are
  skipped, and so are `TEST_BUILD` recipes that need the shell. Tests run in test.pl's environment:
  `OBJC_DEBUG_DONT_CRASH=YES` for `TEST_CRASHES` tests (the runtime prints `objc[pid]: HALTED` and
  exits) and `MallocScribble=1`. Output checks remove upstream `VERBOSE:`
  and `WARN:` lines and honor each case's `TEST_RUN_OUTPUT_FILTER`. A filter
  cannot discard an explicit success or failure marker. Ordinary run patterns
  must match the entire filtered output, including indentation and blank lines.
  The cases in [`FOUNDATION_TESTS`](suites/objc4.py) use
  [declaration-only Foundation and CoreFoundation headers](shims/objc4_arc/)
  and the sysroot's link stubs. The test sources and Objective-C runtime
  declarations still come from the pinned objc4 release. The two `ARCLayouts`
  recipes exercise reflective ivar access and object copies with manual weak
  support enabled and disabled. The two load-image notification tests check
  callback replay and later loads across five dynamic libraries. Alchemy's
  `objc_addLoadImageFunc2` passes an opaque guest snapshot of loaded section
  ranges. Code that reads private dyld fields is unsupported.
  Those four tests, `accessors`, `foreach`, `literals` and `uniquelyref` run
  on Alchemy without an Apple SDK or guest LLVM libraries.
  The uniqueness test checks ownership. Alchemy shares immutable small signed
  numbers in ordinary guest objects, so this pass does not establish support
  for Foundation's tagged number representation. `subscripting` also builds but
  needs the guest LLVM runtime for `_Unwind_Resume`. The no-runtime baseline
  records that missing symbol as a failure. Tests outside that list do not see these headers.
  Set the manual CI input `swift_core=true` or include `[swift-core]` in the
  tip commit message of a push to reuse that push's host builds. Either
  option builds the pinned open-source Swift Core
  for arm64 macOS and reruns `retain-release-helpers` and `swiftobject-no-custom-core`
  with that library on both hosts. Both must pass. Results are archived separately
  as `swift-core-objc4-windows` and `swift-core-objc4-linux` and leave the normal baseline unchanged.
- `libc_apple` and `libpthread` use `darwintest/`, a darwintest-compatible harness. darwintest is not
  open source; the harness implements the macros the way the open-source tests use them. Each
  `T_DECL` is one test, run as `<program> <case>`. POSIX checks accept both
  direct calls and saved results. They sample `errno` immediately after
  evaluating the argument so that a saved failure, as in Libc's `forkpty`
  test, retains the error from the call. Both suites use the upstream
  GNU C11 mode. Defining `_DARWIN_C_SOURCE` globally here would select the
  unlimited-stream ABI for `fdopen`, invalidating Libc's stream-limit checks
  even on macOS. Individual sources can still request that ABI.
  The Libc driver stages
  the pinned input for `ftell_ungetc`, the legacy collation table and the
  compiled subsystem helper in the respective programs' working directories.
  When the private APFS header is absent, a file-specific shim uses the
  upstream `HAS_APFS` guard to compile the two directory walk cases.
  `dirstat_flags` remains a build gap because it needs the APFS setup.
  The `fflush` driver builds six cases independently of the disk image helper.
  Only `fclose_enospc` still needs `hdiutil` and is skipped. The
  `strptime_asctime` case requires Pacific time. It runs with
  `TZ=America/Los_Angeles` on both native and translated hosts.
- `dispatch` copies the pinned swift-corelibs-libdispatch tests from the
  conformance source directory. [The suite](suites/dispatch.py) lists its
  portability patches and uses private headers from Apple's libdispatch release.

## Results

Baselines are in `baseline/`. Each row is test, expected (PASS, FAIL, XFAIL, BUILD, SKIP), owner, and
a note. The harness can classify a failure as XFAIL for several reasons.

- a diagnostic matching the harness's sandbox or launchd/XPC policy patterns;
- an interface Darwin does not have (Linux or musl behaviour, POSIX options macOS lacks);
- a test that needs root, entitlements or kernel features;
- a corresponding failure in the stored native macOS results.

## Comparing SDK headers

`compare_sdk_headers.py` measures source-facing coverage separately from guest
execution. It compares unique Objective-C `NS` class declarations in public
headers. It recognizes GNUstep's generic class macro and the NSObject and NSProxy
roots, and excludes categories, protocols and forward declarations. It reads
conditional declarations without evaluating availability guards. The AppKit
intersection is a useful starting list for missing APIs shared by two other
projects. It is not a percentage of Apple's SDK or of applications that run.

Use the following pinned GitHub source archives to reproduce the comparison.
Store the downloads outside the source tree or under an ignored build directory.

| File | Source |
|---|---|
| `libs-base.tgz` | [GNUstep Base](https://codeload.github.com/gnustep/libs-base/tar.gz/8a5bc77d893f0465c8af3cef1418a14d9e57de26) |
| `libs-gui.tgz` | [GNUstep GUI](https://codeload.github.com/gnustep/libs-gui/tar.gz/11c1e86bd809474aea494bd1ae94972fc70de62c) |
| `darling-cocotron.tgz` | [Darling's Cocotron](https://codeload.github.com/darlinghq/darling-cocotron/tar.gz/f4b7c1609e714a7abf969d6c7cfbd53654f4fa75) |

```sh
python -I scripts/conformance/compare_sdk_headers.py path/to/archives --missing
```

By default the comparison uses `runtime/include`. Pass `--include path/to/sdk/usr/include`
to check a staged SDK. The script reads the archives in memory. It does not
install their headers or link their libraries.
