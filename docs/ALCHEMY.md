# Alchemy command-line runtime

Alchemy is an independent macOS application compatibility layer on x64 Windows
and x64 Linux ([ALCHEMY_HOST_LINUX.md](ALCHEMY_HOST_LINUX.md)). Transmute/fx
executes ARM64 instructions; Alchemy loads Mach-O programs, resolves their
dependencies, implements Darwin startup and library conventions, and translates
supported operating-system requests through its host API (`include/alchemy/host/`).

See [how Alchemy runs MetalFX](ALCHEMY_METALFX.md) for a translated ARM64
example, host GPU captures and a comparison with a supersampled reference.

## Run and inspect

Build with the CMake commands in [ALCHEMY_BUILD.md](ALCHEMY_BUILD.md).
`alchemy` (reference/headless engine) and `alchemy-fx` (production fx engine
with GUI providers, built with `-DTRANSMUTE_WITH_FX=ON`) are placed in the
selected configuration directory (`build\Release\` on Windows, `build/` on Linux).

```powershell
build\Release\alchemy-fx.exe doctor C:\path\to\program
build\Release\alchemy-fx.exe C:\path\to\program argument
build\Release\alchemy.exe --jit --load-base 0x180000000 C:\path\to\program
build\Release\alchemy.exe --jit-stats --dylib-dir C:\guest\libraries C:\path\to\program
build\Release\alchemy-fx.exe --runtime-dir artifacts\alchemy-llvm-arm64 C:\path\to\cpp_program
build\Release\alchemy-fx.exe doctor --deps --scan-bundle --json C:\path\to\Blender.app
build\Release\alchemy-fx.exe install --root C:\Alchemy C:\extracted\QLab.app
scripts\alchemy_install_dmg.ps1 -Dmg C:\Downloads\QLab.dmg -Root C:\Alchemy
```

`doctor` parses and validates the image without executing guest instructions.
It lists the entry, declared dependencies, imports, pointer formats,
and minimum OS/SDK metadata. `--deps` walks the dependency graph;
`--scan-bundle` also inspects packaged plugins and Python extensions. JSON
reports explicitly state that execution has not been verified. That metadata does not establish compatibility
with every application targeting the named macOS version.

`install` copies an extracted `.app` bundle into an Alchemy root's
`Applications` directory. It recreates the bundle's symbolic links without
needing any privilege: directory links become junctions and file links
become hard links, unless the host allows native symlinks. Each link's
original target is recorded in a manifest, and the loader and guest file
services resolve links through it. Guest `/Applications` and `/Library`
map into the root. See the [QLab audit](ALCHEMY_QLAB_AUDIT.md#installing-with-alchemy-install).

To update an app, use a separate source bundle or package and pass
`--replace` or select **Replace if installed** in the desktop installer.
Alchemy stages the copy before moving the old bundle aside. If link creation,
verification or manifest publication fails, it attempts to restore the old
bundle. An interrupted update can leave an `Applications/Name.app.installing`
directory. Check its `previous` folder for the original bundle before retrying.

`alchemy-fx` runs guest code through the fx engine ([FX_ENGINE.md](FX_ENGINE.md))
and includes GUI framework providers (AppKit, Quartz 2D, CoreText,
ImageIO, QuartzCore, Metal-on-Vulkan, OpenGL, media, Security, CFNetwork).
`alchemy` defaults to the reference interpreter; `--jit` uses the legacy
Windows-only x64 block translator with interpreter fallback, and `--jit-stats`
prints translated-instruction counts on stderr. Guest output remains on its
chosen stdout/stderr channel. Successful execution returns the guest exit
status; compatibility failures return a nonzero status and a diagnostic.
`--instruction-limit` sets the reference engine's per-invocation instruction
budget, `--fd N=MODE:TARGET` pre-opens guest file descriptors, and `alchemy
launchd` runs the on-demand session launchd daemon. Options precede the program
path; subsequent arguments belong to the guest.

Supported hosts are x64 Windows 10/11 (or Windows Server 2016+) and x64 Linux
(`ALCHEMY_HOST=linux`; see [ALCHEMY_HOST_LINUX.md](ALCHEMY_HOST_LINUX.md)).

## Intel Mac executables

`alchemy-x64 [--runtime-dir directory]... program [arguments...]` selects
the generic x86_64 slice of a thin or universal Mach-O. Its
[checked interpreter](../src/alchemy/macho_x64.cpp) runs constructors and
`main` in private guest memory. It implements Darwin integer calls, integer
multiply and divide, bit tests, selected XMM moves, packed integer operations
and scalar SSE arithmetic. The default limits are one million instructions,
64 MiB each for the guest heap and thread-local storage, and 16 MiB of output.

The single guest thread gets private copies of initialized and zero-filled
Darwin thread-local data. Function-local C++ statics use checked initialization
guards. On return from `main` or a call to `exit`, the interpreter runs
thread-local destructors first, then C++ destructors and `atexit` handlers in
reverse registration order. All callbacks share the guest instruction and
output limits. `_exit` and the Darwin exit syscall skip this cleanup.

The libSystem subset includes heap, memory and string functions, guest
`getenv`, integer `printf` formats, standard output and error streams, and
Darwin `write` and `exit`. The CLI starts with an empty guest environment.
Non-system code runs as interpreted Mach-O instructions. The loader accepts
registered runtime libraries from explicit directories, checks their source
and SHA-256 against `provenance.json`, and verifies the architecture and
install name. The manifest checks consistency with the local build, so use
trusted runtime directories. `dlopen` and `dlsym` can only access these
startup dependencies.

To try the same XML workload as the ARM64 runner on Windows, build the
[pinned Expat runtime](../runtime/README.md#guest-libexpat) before configuring
CMake. With Clang and ld64.lld available, run the following from the repository root.

```powershell
./scripts/build_alchemy_expat.ps1 -Fetch -Architecture x86_64
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --config Release --target alchemy-x64 alchemy_macho_x64_tests
ctest --test-dir build -C Release -R "^alchemy_macho_x64" --output-on-failure
./build/Release/alchemy-x64.exe ./build/macos-x64/intel_words "A cat hisses" "a"
```

The [C++ word counter](../tests/fixtures/macos/intel_words.cpp) treats each
argument as one line and reports four words, three occurrences of the letter
A (case-insensitive), two lines and 13 bytes for this input. It needs no guest
C++ standard library or Expat package.

The optional `alchemy_macho_x64_expat` test checks all output at two load
addresses and exercises missing and modified runtime packages. Set
`ALCHEMY_EXPAT_X64_RUNTIME_DIR` at configure time for a custom location.
The interpreter still lacks AVX, most SIMD operations, multiple threads,
TLS initializer and module termination pointer sections, C++ exception
handling, cyclic dependencies, reexports and general Intel GUI support.
The rest of this guide describes the ARM64 runners.

## Supported behavior

- Little-endian ARM64 executables using `LC_MAIN`, dylibs, bundles, and
  ARM64 slices selected from universal files.
- Validated segment mapping, zero-filled tails, inaccessible `__PAGEZERO`,
  and final read/write/execute permissions.
- Chained 64-bit and 64-bit-offset fixups, conventional dyld rebasing/binding,
  eagerly resolved lazy imports, exported-symbol tries, dependency reexports,
  weak definitions, and null unresolved weak imports.
- Guest dependencies addressed through `@rpath`, `@loader_path`, `@executable_path`, or
  explicit host dylib directories. System library identities use Alchemy
  replacements. The exceptions are the allow-listed guest runtime libraries
  from `--runtime-dir`, which must have verified provenance.
- Conventional `__mod_init_func` pointers and modern `__init_offsets`
  initializers, once per image after all binding,
  before main. An initializer's raw exit stops process startup.
- Guest `argc`, `argv`, inherited UTF-8 environment strings, and an `apple`
  vector containing `executable_path=PATH`, with aligned guest stack storage.
- `dlopen`/`dlsym`/`dlclose`/`dlerror`/`dladdr` and basic dyld image queries.
  Last close can run the image's destructors and remove callbacks and unmap
  an unused, single-threaded Mach-O bundle. Dylibs, providers, `RTLD_NODELETE`,
  TLS, Swift metadata and bundles with known live references stay resident.
  Eligible FX bundles use JIT translation so background compilation cannot
  read unmapped headers. Callers must stop using symbols before closing.
- Independent libSystem services for memory, allocation, strings, numeric
  formatting, opaque stdio objects, files/directories, environment, clocks,
  entropy, C/POSIX locale, and checked whole-region VM operations. Darwin
  values and guest structures are translated explicitly.
- Darwin pthread workers, mutexes, conditions, rwlocks, once, keys,
  thread finalizers, isolated errno, and Mach-O thread-local storage, using
  Transmute's existing shared-address-space workers.
- Bounded Objective-C class/category registration, ABI-preserving message
  dispatch, strong ARC and per-thread autorelease pools; CoreFoundation value
  types and a small Foundation value bridge. See the
  [exact object profile](ALCHEMY_OBJC_CF.md) for supported behavior and limits.
- Raw BSD file calls and `exit=1` through `svc #0x80`, including
  Darwin errors and carry flags. Unknown BSD calls return `ENOSYS`.
- Guest child processes (fork/exec, popen, system) under a launcher; see
  [Installers and child processes](#installers-and-child-processes).

`--runtime-dir` selects independently built ARM64 guest runtime libraries:
LLVM's `libc++`, `libc++abi` and `libunwind` (`scripts/build_alchemy_llvm.ps1`),
Expat's `/usr/lib/libexpat.1.dylib` (`scripts/build_alchemy_expat.ps1`),
libxml2 (`scripts/build_alchemy_libxml2.ps1`), libxslt/libexslt
(`scripts/build_alchemy_libxslt.ps1`), libcurl (`scripts/build_alchemy_libcurl.ps1`),
vendored libffi, SQLite and ICU ([ALCHEMY_OSS_RUNTIMES.md](ALCHEMY_OSS_RUNTIMES.md)),
and the Swift 6.2 stdlib, overlays and frameworks ([ALCHEMY_SWIFT.md](ALCHEMY_SWIFT.md)).
Only the allow-listed Apple identities are accepted, and only with a matching
`provenance.json` beside them. See [runtime build instructions](../runtime/README.md#runtime-identity-allow-list).
Without those libraries, `/usr/lib/libc++.1.dylib` and `/usr/lib/libxml2.2.dylib`
remain declaration-only identities for programs importing no exports from them.
Unsupported strong symbols fail before execution. Authenticated pointers/arm64e,
custom dynamic linkers, and encrypted code fail explicitly. Code-signature blobs
are retained as bounded metadata; Alchemy does not implement macOS trust
enforcement. Under `libSystem`, `setlocale`/`newlocale` support C/POSIX,
UTF-8, ISO8859-1, and EUC-JP/CN/KR locales (while CoreFoundation and Foundation
use the host locale and ICU via `host::locale` and `host::icu`). Under `alchemy-fx`, `mmap(MAP_SHARED)` and `shm_open` objects are
host file sections shared between Alchemy processes ([ALCHEMY_PROCESS.md](ALCHEMY_PROCESS.md)),
`vm_remap` supports writable shared aliases and immutable code copies, and
in-process `sigaction` signal delivery and Mach IPC are implemented. Custom
pthread stack addresses remain unsupported. A parent can terminate a child,
request a [cooperative stop or resume](ALCHEMY_PROCESS.md#exit-status-and-signals)
and collect its status. Arbitrary cross-process signal handlers remain open.

## Installers and child processes

These behaviors were added for an add-on installer for Blender (a wxWidgets/Cocoa
program run in its command-line mode), which installs headless as root
(`ALCHEMY_SUPERUSER=1`).

- **Guest file system.** `translate_path` (`darwin/libsystem/services_impl.hpp`) maps an
  absolute guest path as follows. `/tmp` is the host temporary directory.
  `/System/Library/Fonts/...` is a read-only view of the host's system fonts
  (the Fonts known folder). fontconfig apps look there, and writes there fail
  with EROFS (`refuse_read_only`). The guest can traverse `/System`,
  `/System/Applications`, `/System/Library` and `/System/Library/Frameworks`
  without creating directories in the writable app root. `NSFileManager`
  and `CFURLEnumerator` use the same list of system directories. File URLs
  report these directories as readable and read-only. System applications are absent, and
  framework providers can supply bundle URLs without installing files in
  that listing. The Fonts entry appears only when the host
  supplies a system font directory. The view omits per-user fonts and
  `statfs` does not report MNT_RDONLY for it.
  `/Volumes/<letter>/...` is that host drive. With an Alchemy root configured
  (`--root`, `ALCHEMY_ROOT`, or a `.alchemy-root` marker above the program),
  `/Applications`, `/Library`, `/Users`, `/etc`, `/opt`, `/private`, `/usr` and
  `/var` live under the root. On Windows, `/Volumes` lists the host drive
  letters. Other absolute paths on Windows resolve relative to the drive
  root of the working directory. That
  drive root is the `root` member, set in `DarwinServices::Impl`'s
  constructor. An installer that writes system locations therefore needs a
  root, or it writes into the host drive.
- **Superuser.** The guest identity is uid/gid 1000. `ALCHEMY_SUPERUSER=1` in
  the environment starts the process as root, the explicit equivalent of
  `sudo`. A root process may then change its real and effective ids between 0
  and 1000 under setuid(2) rules. Host files stay owned by the host user.
  `AuthorizationExecuteWithPrivileges` fails explicitly, because no
  privileged helper process can be launched.
- **Child processes.** The [Darwin process model](ALCHEMY_PROCESS.md) supports
  pipes, `posix_spawn`, `exec*`, `wait*`, `kill`, `popen` and `system` with a
  built-in POSIX shell subset. Spawn and exec pass the runtime options and
  `--root` to a new Alchemy process. FX selects a
  [separate process](ALCHEMY_PROCESS.md#fork-and-vfork) by default for
  eligible single-threaded ARM64 executables that import `fork` or `forkpty`
  directly. Each child restores a bounded snapshot of guest state. Other
  guests and `vfork` use a temporary worker until exec or exit.
  A fork child's `setenv` and credential changes
  are its own and reach its exec'd image. A child of a root process is root.
  `socketfilterfw` is a built-in tool: no application firewall exists under
  Alchemy, so adding an exception is a no-op.
- **Links without privilege.** Inside the root, `symlink(2)` falls back to a
  recorded run-time link: a junction for a directory, or a hard link (else a
  copy) for a file. The link is recorded in `.alchemy/links/runtime.tsv`.
  `unlink` removes the link and its record. A dangling link cannot be
  represented and fails.
- **Large images.** An LC_SYMTAB string table of at least 16 MiB inside
  `__LINKEDIT` (the installer keeps a 1.85 GB payload there) is not read
  into memory. Only the names the symbol table uses are mapped; the rest of
  `__LINKEDIT` is reserved address space, so a guest read of it faults. A
  guest `malloc` block may be up to 4 GiB, because the installer reads its own
  1.9 GB executable.
- **Bind-time surface.** Every strong import of the installer resolves under
  `alchemy-fx`. The values are headless-correct: geometry, `CGColor`, no
  displays, no Carbon events or hot keys, no printers, UTType, `Gestalt`,
  Launch Services without applications, `NSUserDefaults` (volatile),
  `NSAppleEventManager`, and the process manager. In `alchemy.exe`, some AppKit
  classes are headless shells (`src/alchemy/darwin/shells.hpp` and per-framework
  `*_headless.cpp` files) that fail with "unsupported in a headless process"
  when drawing, text layout or image codecs are called. In `alchemy-fx`, the
  full GUI providers own those names directly
  ([ALCHEMY_PROVIDERS.md](ALCHEMY_PROVIDERS.md)).
- **Diagnostics.** `ALCHEMY_TRACE_CALLS=_open,_fork` (symbol prefixes, or
  `*`) logs provider calls with their first arguments and results to stderr.

## Alchemy SDK

The [SDK builder](../scripts/build_alchemy_sdk.py) stages the project's
[headers](../runtime/include), Clang module map and `.tbd` link interfaces
generated from the FX provider inventory. Its target is `arm64-apple-macos11`.
After [configuring an FX build](ALCHEMY_BUILD.md) with guest fixture tools,
use a new destination directory.

```powershell
cmake --build build --config Release --target alchemy-fx alchemy_personality_fixtures
python -I scripts/build_alchemy_sdk.py --build build --out artifacts/AlchemySDK-arm64
```

Use `--check-only` in place of `--out artifacts/AlchemySDK-arm64` to discard
the temporary SDK after verification. Adding `--blender-source <blender>` and
`--llvm-source <llvm-project>` includes Blender's `GHOST_SystemPathsCocoa.mm`
and a test driver. The script needs local source trees for this optional check.

On 2026-12-13 the Windows x64 check with those sources compiled 332 standalone
headers, imported 32 modules in Objective-C and Objective-C++, and linked and
ran 48 guest programs at both their default base and `0x120000000`. Header
compilation checks declarations. A successful link checks symbol availability.
Each guest run checks only the behavior exercised by that program. These counts
have no denominator for the whole Apple SDK.

On 2026-12-16 the source tree contains 413 headers in `runtime/include`,
36 top-level modules in [Alchemy.modulemap](../runtime/include/Alchemy.modulemap)
and 77 standard guest programs in the SDK builder. Windows and Linux FX add
four process-mode programs covering pthreads, signals, static Objective-C
methods and in-progress class initialization. The optional Blender source check
adds one more program. Windows and Linux FX run the fork environment and
`pthread_atfork` programs in both worker and process modes. The environment
program also checks automatic mode. The Metal texture check can skip on hosts without
a device. These are inventory counts. The [Mac tool checks](ALCHEMY_TOOL_COMPARISON.md#check-real-mac-programs-without-collecting-timings)
separately exercise guest CMake, Ninja, Cargo and compiler workflows.

The availability headers follow Clang's deployment target. The SDK ceiling
defaults to macOS 11.0 or a later deployment target, and callers can set it
explicitly. The runtime reports macOS 14.0 to `@available` and
`__builtin_available`. The SDK verifier checks direct availability and
deprecation annotations at two deployment targets. Scoped annotation
pragmas remain unsupported.

## Fixtures and verification

With Clang and `ld64.lld` available, CMake builds project-owned Mach-O fixtures
under `build/macos` using local declarations or project headers. The
`link_system.dylib` and `link_cpp.dylib` outputs are
project-authored link-only inputs. They are never runtime replacements and
their placeholder functions must never supply successful application output.

The integration suite checks exact hello-world output, relocation, guest dylib
exports and initialization, raw syscall output and exit, startup argument
vectors, constructor exit, unsupported formatting, and actual x64 translation.
Standalone engine, loader, and Darwin suites test malformed inputs, mapping
permissions, unavailable reservations, trap accounting, syscall errors, partial
output, and checked guest pointers. The original Windows suite remains enabled.

[CI](../.github/workflows/ci.yml) runs Windows core and FX configurations,
Linux [headless](../scripts/ci/linux_tests.txt) and
[Xvfb](../scripts/ci/linux_xvfb_tests.txt) selections, and regression checks
from [six upstream suites](../scripts/conformance/README.md). Local application
and runtime tests depend on their fixtures being installed. Early
milestone verification logs are preserved in
[ALCHEMY_EXPANSION.md](ALCHEMY_EXPANSION.md),
[ALCHEMY_OBJC_CF.md](ALCHEMY_OBJC_CF.md), and
[ALCHEMY_BLENDER_AUDIT.md](ALCHEMY_BLENDER_AUDIT.md).

### Upstream regression requirements, 2026-12-15

The [Apple libc baseline](../scripts/conformance/baseline/libc_apple.tsv)
requires 285 of 330 recorded cases to pass. The
[objc4 baseline](../scripts/conformance/baseline/objc4.tsv) requires 156 of
202. We first promoted 89 libc and 24 Objective-C cases after matching the same
names on [Apple Silicon](https://github.com/salatka23/transmute/actions/runs/49364390930),
Windows and Linux in [two](https://github.com/salatka23/transmute/actions/runs/49351334729)
[separate runs](https://github.com/salatka23/transmute/actions/runs/49357115890)
and on Linux in [two](https://github.com/salatka23/transmute/actions/runs/49366038538)
[follow-ups](https://github.com/salatka23/transmute/actions/runs/49368630109).
Another 11 libc and 18 Objective-C cases passed on both Apple Silicon runs
([first](https://github.com/salatka23/transmute/actions/runs/49364390930),
[second](https://github.com/salatka23/transmute/actions/runs/49383536662))
and on both hosts in [two](https://github.com/salatka23/transmute/actions/runs/49383531115)
[more runs](https://github.com/salatka23/transmute/actions/runs/49393564347).
The additions include directory statistics, floating-point parsing, custom
reference counting, priority donation during class initialization and unwinding.
We then added six cases covering failed `forkpty` cleanup, stdio limits,
the AppleScriptObjC bundle category and packed and raw class pointers.
All six passed in both Apple Silicon controls
([first run](https://github.com/salatka23/transmute/actions/runs/49414902030),
[second run](https://github.com/salatka23/transmute/actions/runs/49424903778))
and in both translated runs on Windows and Linux
([first run](https://github.com/salatka23/transmute/actions/runs/49402825773),
[second run](https://github.com/salatka23/transmute/actions/runs/49414873386)).
The bundle check does not exercise script execution.
These links document individual case results. Some runs also found unrelated
regressions. A failure in a required case blocks the build.

The totals include build failures, skips and expected failures. Two recorded
libc cases target iOS or arm64e and drop out of the compiled macOS arm64
inventory after preprocessing. Push CI uses `--quick`, which omits most
cases outside the required set. A full run can pass more than the baseline
requires. See the [conformance guide](../scripts/conformance/README.md)
for the comparison by test name.

### Selected upstream checks on Windows x64, 2026-12-13

These runs used `alchemy-fx` and the [saved macOS results](../scripts/conformance/baseline/macos).
The selections stayed fixed between runs. Neither selection lost a passing case.

- **POSIX signals** improved from 198 to 224 passes in 225 cases with
  `ALCHEMY_FORK_MODE=process`. The 26 gains were `sigaction/4-27` through
  `4-52`. The remaining `pthread_kill/8-1` also failed on macOS. The filter
  was `^posix/(sigaction/(22|23|25|4|8)-[0-9]+|sigpending/.*|raise/.*|pthread_kill/.*)$`.
- **Objective-C** improved from 100 to 105 passes in 119 cases with the
  default worker and the guest LLVM runtime. The selection used the macOS
  passes in [objc4](../scripts/conformance/baseline/macos/objc4.tsv) except
  `bigrc`, `forkSync` and `release-race`. The gains were `exc`,
  `fakeRealizedClass`, `fakeRealizedClass2`, `imageorder` and
  `rr-autorelease-fast`. At the time of this run, throwing through
  `+initialize`, alternate exception handlers and several fork and runtime
  metadata cases failed. See the [guest exception support](../runtime/README.md)
  for the newer runtime and the required guest libraries.

See the [translated LLVM check](ALCHEMY_TOOLCHAIN_PLAN.md#compile-and-link-with-translated-macos-llvm)
for a separate end-to-end test of SDK headers, linker inputs and guest execution.

### External smoke test

Use this configuration option to test a user-owned binary without copying it:

```powershell
cmake -S . -B build -DALCHEMY_EXTERNAL_SMOKE_BINARY=C:/path/to/program
cmake --build build --config Release
ctest --test-dir build -C Release --parallel 4 --output-on-failure
```

## Ownership and provenance

The engine owns CPU execution, checked memory, generic SVC events, and JIT.
The loader owns Mach-O formats, mappings, exports, and fixups. The Darwin
runtime owns guest ABI decoding, startup vectors, output, and syscall policy.
`ProcessContext` owns process services and `ThreadContext` owns errno, dynamic
loader errors, TLS, and thread cleanup. `ModuleLoader` owns dependency discovery,
linking, handles, symbol scopes, and initialization. The Alchemy engine adapter
uses existing engine APIs; engine requirements are documented separately.

The project supplies its own Darwin and framework implementations. Proprietary
macOS system libraries, SDK payloads and the dyld shared cache are not included.
The [third-party notices](../THIRD_PARTY_NOTICES.md) and
[guest runtime notices](../runtime/THIRD_PARTY_NOTICES.md) cover separately
licensed components and optional source builds.

Interface references used in the design include
[Apple's ARM64 ABI](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms),
[LLVM 19.1.5 Mach-O format definitions](https://github.com/llvm/llvm-project/blob/llvmorg-19.1.5/llvm/include/llvm/BinaryFormat/MachO.h),
[published dyld startup contracts](https://github.com/apple-oss-distributions/dyld/blob/main/dyld/dyldStartup.s),
and [published Darwin syscall contracts](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/dev/arm/systemcalls.c).
The initial design investigation inspected published implementation files to
confirm interface facts. This is an independent, specification-driven
implementation; it does not claim a formal clean-room process.

Clang and LLD are external build tools. Any later non-Apple dependency requires
license review and preservation of its own notices. LLVM's terms are documented
in its [licensing policy](https://llvm.org/docs/DeveloperPolicy.html#copyright-license-and-patents).
An external sample remains a local test input until its redistribution rights
are established. These engineering controls do not give blanket legal clearance.
Public distribution requires review of applicable licenses, interoperability
rules, and branding; Apple's software licenses can be reviewed at its
[license index](https://www.apple.com/legal/sla/).

## Milestones and ongoing work

For runnable command-line comparisons, see [Ninja, CMake, CTest and CPack under
Alchemy and Darling](ALCHEMY_TOOL_COMPARISON.md).

The initial CLI, bundled Python ([ALCHEMY_PYTHON.md](ALCHEMY_PYTHON.md)),
AppKit/Quartz2D/Metal GUI, multi-process Chrome ([ALCHEMY_CHROME_AUDIT.md](ALCHEMY_CHROME_AUDIT.md)),
VS Code ([ALCHEMY_VSCODE.md](ALCHEMY_VSCODE.md)), QLab ([ALCHEMY_QLAB_AUDIT.md](ALCHEMY_QLAB_AUDIT.md)),
and Linux host ([ALCHEMY_HOST_LINUX.md](ALCHEMY_HOST_LINUX.md)) milestones are
implemented. Ongoing tracks live in [ROADMAP.md](../ROADMAP.md):

1. Raise conformance pass rates across the six open-source suites on Windows
   and Linux.
2. Add case-insensitive root lookups on Linux and close remaining desktop gaps.
3. Expand SDK ABI checks and work toward a [self-hosting
   toolchain](ALCHEMY_TOOLCHAIN_PLAN.md).
4. Continue closing fx code-generation and multi-process memory gaps.

OS boot and kernel drivers are outside this user-space application runtime.
