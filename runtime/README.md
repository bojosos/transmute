# Guest LLVM runtimes

`scripts/build_alchemy_llvm.ps1 -Fetch -Runtime all` builds LLVM 19.1.5 runtime
sources for ARM64 Mach-O using Clang and Mach-O LLD. The default outputs and
source checkout live under ignored `artifacts/` directories. The script verifies
commit `ab4b5a2db582958af1ee308a790cfdb42bd24720` before building.

The build includes libc++, libc++abi, libunwind and the compiler-rt integer
builtins required by libc++. These are guest ARM64 libraries executed by
Transmute. The ABI library reexports the unwinder, and libc++ reexports the ABI
library and loads compiler builtins. Configure Alchemy's `--runtime-dir` with the output
directory. The runtime loader accepts the approved independently built library
identities; it does not search Apple installations or SDKs.

The authored builds target generic ARMv8-A to keep their instruction requirements
explicit. Stock macOS applications can use newer instructions and need separate
Transmute coverage. The script writes `provenance.json` with the pinned commit,
target flags, compiler/linker versions, authored header hashes, output SHA-256
hashes, and license-file hashes for each completed invocation.

The ARM64 unwinder uses LLVM's five applicable source files. Platform sources
that preprocess to empty translation units are excluded because LLD 19 otherwise
emits duplicate zero entries at their compact-unwind boundaries. Cross-dylib
exception fixtures verify handler discovery, stack cleanup, and guest context
restoration. For diagnosis, `-UnwindTrace` enables LLVM's upstream tracing hooks;
guest environment variables select the traces.

`runtime/include` contains independently authored interface declarations and
build configuration. The headers describe the supported Darwin LP64 profile,
including 64-byte mutexes, 48-byte conditions, 200-byte rwlocks, 128-byte
multibyte state, 32-bit `wchar_t`, and 144-byte `stat`. File streams are opaque
guest objects. These declarations supply no Apple implementations.

## Building an Alchemy SDK

With `alchemy-fx` and `alchemy_personality_fixtures` built in a configured
tree, point the SDK builder at a new directory. For example, on Windows use

```powershell
python -I scripts/build_alchemy_sdk.py --build build-fx --out artifacts/AlchemySDK-arm64
```

The builder stages project headers and derives text-based link stubs from
the engine's registered providers. It checks each public header on its own
and imports all Clang modules together in Objective-C and Objective-C++.
The [module guest](../tests/sdk/modules.m) imports Cocoa, AppleScriptObjC, ObjectiveC, Dispatch,
Mach, Accelerate, CoreMedia, CoreVideo, CoreServices, CommonCrypto and
Security and calls each module. Clang
autolinking supplies the framework names for this test.

The [sample](../tests/fixtures/macos/sdk_customer.m) and the [guest tests](../tests/sdk)
link with Mach-O LLD against the staged stubs and run at two load addresses.
The builder publishes the directory and its SHA-256 manifest after validation.
If neither run finds a Metal device, the builder reports the texture test
as skipped. Device availability must agree across both runs. Use
`--engine` and `--fixture` for nonstandard build layouts.

The guest checks exercise these parts of the SDK.

- Objective-C class initialization, autorelease pools, weak references,
  protocol metadata, class duplication, dynamic method dispatch and the
  strong and weak ivar layouts used by reflective reads, writes and copies.
- [Logging](../tests/sdk/oslog.m) checks public and private arguments, precision,
  disabled messages and forward and reverse enumeration in the current
  process. Signposts remain disabled.
- [Dispatch](../tests/sdk/dispatch.c) exercises queue-specific data, target
  queues, barriers, object lifetimes, finalizers and asynchronous pipe I/O.
- [File I/O](../tests/sdk/aio.c) covers per-request and grouped operations,
  cancellation, signals, kqueue notifications and descriptor replacement.
  [Process checks](../tests/sdk/posix.c) verify resource limits across fork
  and exec, shell arguments, Darwin system queries and signals between a
  child and its guest parent. The [fork environment check](../tests/sdk/fork_environment.c)
  also replaces the environment vector and exercises successful and failed
  exec calls. It and the [atfork check](../tests/sdk/fork_atfork.c) run
  in both worker and process fork modes on Windows and Linux FX. The
  environment check also exercises automatic process selection, including
  refusal with open streams, directory handles or dynamic loader state.
  A [signal guest](../tests/sdk/fork_signals.c) verifies delivery to a
  child process, interrupted waits, signal masks and job control.
  [Stream tests](../tests/sdk/wide_stdio.c) distinguish Darwin's counted
  and unlimited stdio entry points. The process checks also verify that
  a later `popen` shell inherits a duplicate but excludes the original pipe.
- [Directory checks](../tests/sdk/directory.c) cover file tree traversal,
  descriptor-relative operations, sorting callbacks and symlink handling.
  They rename an open file and reuse its old name to catch timestamps or
  extended attributes applied to the wrong file.
  The [CFURL](../tests/sdk/cf_urls.c) and [Foundation](../tests/sdk/text_pipeline.m)
  programs exercise relative URLs, escaping and query round trips.
- [Thread checks](../tests/sdk/threads.c) cover suspended creation, resume,
  introspection, stack bounds, QoS and pthread-specific values in a fork child.
  [Mach checks](../tests/sdk/mach.c) cover the calling thread's basic and
  timeshare records, including buffer sizes and invalid policy errors.
  [Signal checks](../tests/sdk/signals.c) exercise a full-width ARM64 stack
  probe and alternate stack delivery without allocating a large stack.
- [Math](../tests/sdk/math.c) exercises arm64 floating-point flags and
  rounding, including very small arguments and Bessel function zeros.
  [Text](../tests/sdk/text.c) covers Darwin regex flags, capture ranges,
  length-delimited patterns and BSD escaping. [Wide stdio](../tests/sdk/wide_stdio.c)
  covers multibyte conversions, stream hooks, reopening files and the Darwin
  error list through `ENOTCAPABLE`.
- [Calendar parsing](../tests/sdk/calendar.c) covers signed years, leap days,
  timestamp overflow and conversion from numeric offsets into a guest time
  zone. It distinguishes both occurrences of a repeated local hour.
  Alchemy resolves guest `TZ` names through the host IANA database without
  changing the host time zone. Full POSIX rule strings are unsupported.
- Foundation collections, pointer identity and weak keys, Unicode and URL
  conversions, files, documents, XML and binary property lists, locks and
  operation dependencies. Calendar checks cover leap days, strict and lenient
  parsing, and seasonal offsets in Europe/Sofia.
- Foundation JSON and property list streams, including short transfers and
  I/O errors. The caller opens the streams. Serialization buffers a full
  document in memory.
- AppKit collection views, outline views, split views, grids, stacks, bitmap
  storage and drawing, plus WebKit, MetalFX and Core ML/Vision. Table view
  checks include fractional row bounds, selection and hidden columns.
- [Private pasteboards](../tests/sdk/pasteboard.m) preserve ordered item
  snapshots and filter file URLs by content type without changing the
  desktop clipboard.
- [Metal texture transfers](../tests/sdk/metal_texture.m) preserve row and
  image padding for array slices and 3D regions. A guard page checks the
  bounds of a transfer.
- [Signal tests](../tests/sdk/signals.c) exercise handler masks, nested
  delivery, pending signals and child exit status. The separate
  [process tests](../docs/ALCHEMY_PROCESS.md) cover concurrent FX forks.
- Darwin child processes, pipes, memory mapping, character widths and BSD
  byte escaping. The Mach guest uses local ports and memory in its own task.
- Darwin directory iteration, wide stream encoding, caller-supplied pthread
  stacks and introspection hooks. Callers must keep stack memory mapped until
  the thread exits.
- Dispatch queues, groups and synchronization, plus kqueue timers, pipe
  readiness and user events. Dispatch QoS is a scheduling hint. User events
  share the existing millisecond polling loop.
- Accelerate matrix, vector and complex arithmetic and radix-2 FFTs.
- Core Graphics and ImageIO bitmap and PNG callbacks, CoreMedia time
  rounding and sample buffers, CoreVideo pixel buffers and offline audio.
- [CommonCrypto](../tests/sdk/common_crypto.c) digest contexts, HMAC, random
  bytes, AES, PBKDF2 and block-sized IV reads at a page boundary. Contexts
  have Darwin sizes and alignments. Treat the stored state as opaque.
  Cipher availability depends on the host crypto backend.
- [Security](../tests/sdk/security.c) random bytes, certificate parsing
  errors, policy creation and property round-trips. The SDK exposes a
  subset of Security.framework. This check does not evaluate trust chains.

Use `--check-only` in place of `--out` for a disposable build. On Windows,
CTest registers this as `alchemy_sdk_staged` when Python 3, Clang, Mach-O
LLD, the engine and the personality fixtures are configured.

For an optional upstream source check, supply local Blender and llvm-project
source trees. This example was tested with Blender `62c1db4208e8` and LLVM
`llvmorg-19.1.5`.

```powershell
python -I scripts/build_alchemy_sdk.py --build build-fx --check-only --blender-source artifacts/blender-source --llvm-source artifacts/alchemy-llvm-source
```

The [driver](../tests/sdk/blender_paths.mm) links the original
`GHOST_SystemPathsCocoa.mm` with link-time optimization and calls its user,
system, downloads and application bundle path queries. The test leaves the
host's recent files alone. It exercises one Blender component. The staged
SDK contains no Blender or LLVM sources.

The [Objective-C lifetime guest](../tests/sdk/objc_lifetime.m) checks image
paths, nested class lookups, changes to an object's class, custom weak
reference methods and cleanup of associated values. Weak loads pin live
objects while guest methods run. The ordinary weak store and initialization
calls stop the guest if a tracked object refuses a weak reference. Their
`OrNil` variants store nil in that case. These checks cover objects managed
by Alchemy and leave Swift's separate memory management outside their scope.

The [collections guest](../tests/sdk/foundation_collections.m) bounds the
number of comparator calls when searching for the last of 240 equal values.
Sorting is serial. Mutable and immutable strings use the same supported
regular expression subset. [CoreFoundation URL tests](../tests/sdk/cf_urls.c)
exercise UTF-8 percent escapes and POSIX file paths. Alchemy resolves a
relative URL against its base eagerly, so the original relative spelling
and base are not preserved separately.

Use the resulting directory as Clang's `-isysroot` and LLD's `-syslibroot`
for `arm64-apple-macos11`. Each generated stub records symbols available
to the linker. Runtime behavior, supported selectors, and source header
coverage vary by provider. [Swift modules](../docs/ALCHEMY_SWIFT.md) and
LLVM C++ runtimes have separate builds. Regenerate the SDK when the
providers or headers change.

## LLVM ABI and notices

The C++ ABI is LLVM's stable version 1 in namespace `__1`. Matching these names
does not prove compatibility with Apple's libc++ variants. Stock applications
still require symbol and object-layout validation against their dependencies.
Unavailable strong imports fail before guest startup. Guest unwinders cannot
walk arbitrary host service callbacks. For Objective-C `+initialize`,
`+resolveClassMethod:` and `+resolveInstanceMethod:`, [guest helpers](guest/objc_initializer.cpp)
in Alchemy's libc++abi capture the primary exception. After the provider
finishes its work, the guest rethrows it on the original caller's stack. Rebuild the
guest ABI library to use this path with an older runtime directory.

The desktop `objc_addExceptionHandler` and `objc_removeExceptionHandler`
interfaces track registrations per guest thread. During cleanup the Objective-C
personality distinguishes nested catches using Clang's arm64 Mach-O call-site
tables with a function-relative landing-pad base and ULEB128 or 32-bit fields.
Unwinding exclusively through C++ frames is outside this path. Process-mode
fork rejects live alternate handlers.

The LLVM libraries retain Apache-2.0 with LLVM-exception licensing and other
notices included by their source distributions. The build copies the root and
component license files and `THIRD_PARTY_NOTICES.md` beside its outputs. The
additional Ryu attribution and Boost notice are preserved in that document.
Project-authored declarations,
adapters and fixtures retain the project's MIT license. Do not redistribute
the externally supplied sample or Apple application binaries as fixtures.

## Check the arm64 guest SDK

The headers under `runtime/include` can be used directly with Clang. Use
`-target arm64-apple-macos11 -nostdlibinc -I runtime/include` for Objective-C
and Objective-C++ sources. The AppKit and Foundation declarations cover a
subset of the providers. Some services require `alchemy-fx`, including AppKit
controls, NSJSONSerialization and Quartz drawing. A declaration does not
guarantee that every option is supported.

Run the standalone checks from the repository root with Clang on PATH.

```sh
cmake -P tests/sdk/check.cmake
cmake -DALCHEMY_FX=/path/to/alchemy-fx -P tests/sdk/check.cmake
```

The first command compiles C, Objective-C and Objective-C++ Mach-O objects
with only the project headers and Clang's resource headers. It checks arm64
layouts, selector result types and expected errors for invalid calls.
It also compiles the 15 Objective-C public headers separately and as a group
in C, C++, Objective-C and Objective-C++. The macro checks compare against
Clang and the prerequisite headers in the same language mode. The
second also uses `ld64.lld` and runs thirteen programs without opening windows.
The programs test collection and JSON handling, notifications, control actions
and constraints, bitmap drawing, Objective-C runtime lookup, dispatch,
directory traversal, symbolic links, POSIX file and terminal APIs and child exit
status. Both the fork environment and `pthread_atfork` programs run in worker
and process modes. The environment check also runs in automatic mode.
Both Objective-C fork checks and the pthread and signal checks use process
mode, for sixteen guest runs in total.
Set `ALCHEMY_CLANG` or `ALCHEMY_LD64_LLD` with `-D` for nonstandard tool
paths. Standalone outputs go to `artifacts/sdk` by default.

With testing enabled and Clang available, `ctest -R '^alchemy_sdk$'` runs
the same check from the build directory. It includes guest execution when
the build has the `alchemy-fx` target and Mach-O LLD.

## Guest libexpat

`scripts/build_alchemy_expat.ps1 -Fetch` builds Expat 2.8.5 (MIT, tag
`R_2_8_5`, commit `4b3f0b06f39fb5529cead381694f8929901bc273`, verified before
building) into `artifacts/alchemy-expat-arm64/libexpat.1.dylib` by default.
Use `-Architecture x86_64` to build the Intel guest library separately in
`artifacts/alchemy-expat-x86_64` for [alchemy-x64](../docs/ALCHEMY.md#intel-mac-executables).
Both builds use the same source and export list. The library
uses the install name `/usr/lib/libexpat.1.dylib`, with compatibility version
7.0.0 and current version 8.0.0. These are the versions macOS applications
record for libexpat.1; a Blender add-on installer requires
compatibility version 7.0.0. The library exports exactly Expat's public API,
the 72 names in upstream's `libexpat.def`, without `XML_GetAttributeInfo`.
That is upstream's default profile: DTD, general entities and namespaces are
on, and attribute offsets are off. Releases of macOS that ship an older Expat
export a subset of these names. The script fails if the export set differs
from the definition file. It also fails if the objects import any libSystem
symbol outside its reviewed list of 18 names. Those names bind two-level to
`/usr/lib/libSystem.B.dylib` through a generated link-only interface, and
Alchemy's libSystem provider implements them. Hash-salt entropy comes from
`arc4random_buf`. `runtime/expat/expat_config.h` replaces the generated
configuration header, and no Apple SDK is used.

Pass the output directory with an additional `--runtime-dir`. For example:
`alchemy-fx --runtime-dir artifacts\alchemy-llvm-arm64 --runtime-dir artifacts\alchemy-expat-arm64 app`.

## Guest libxml2

`scripts/build_alchemy_libxml2.ps1` builds libxml2 2.15.4 (MIT) from the sources
vendored in `third_party/libxml2` (byte-identical to the release tarball; the
script checks every file against `third_party/libxml2/PROVENANCE.md` before
building) into `artifacts/alchemy-libxml2-arm64/libxml2.2.dylib`. The library
uses the install name `/usr/lib/libxml2.2.dylib`, with compatibility version
10.0.0 and current version 10.9.0, the versions macOS applications record for
it (lld, clang and cmake among them). The feature set is upstream's default
plus Schematron and the HTTP ABI stubs; ICU, zlib and the legacy APIs are off.
Character sets libxml2 does not decode itself (UTF-32, UCS-4) go through
`/usr/lib/libiconv.2.dylib`, Alchemy's libiconv provider. Every non-static
symbol is exported, as upstream builds it, plus names macOS's libxml2.2 still
exports and 2.15 dropped: `inputPush`, `valuePush` and `valuePop` (linker aliases of
`xmlCtxtPushInput`, `xmlXPathValuePush` and `xmlXPathValuePop`) and the nanoFTP
client, which fails the documented way (`runtime/libxml2/nanoftp_compat.c`). The script fails if the objects
import any libSystem symbol outside its reviewed list. `runtime/libxml2/config.h`
replaces the generated configuration header, the script fills in upstream's
`xmlversion.h.in`, and no Apple SDK is used. The output's `include/` holds the
public headers for runtimes built on top of libxml2.

Without the runtime, `/usr/lib/libxml2.2.dylib` stays a declaration-only
identity: programs that link it without calling it still load, and a call
fails as an unresolved import.

## Guest libxslt and libexslt

`scripts/build_alchemy_libxslt.ps1 -LibXml2Directory <libxml2 runtime>` builds
libxslt 1.1.45 and libexslt 0.8.25 (MIT) from the sources vendored in
`third_party/libxslt` (checked against its `PROVENANCE.md`) into
`artifacts/alchemy-libxslt-arm64`: `libxslt.1.dylib` (install name
`/usr/lib/libxslt.1.dylib`, compatibility version 3.0.0, current version
3.45.0) and `libexslt.0.dylib` (`/usr/lib/libexslt.0.dylib`, 9.0.0 and 9.25.0),
libtool's Darwin versions for these releases. Both link two-level against the
guest libxml2 runtime, whose output directory supplies the headers. The
profiler and threads are on; the debugger, modules and EXSLT crypto (which
needs libgcrypt) are off. The script pins the libSystem imports and fills in
upstream's `xsltconfig.h.in` and `exsltconfig.h.in`; `runtime/libxslt/config.h`
replaces the generated configuration header. Run programs with both runtime
directories (`--runtime-dir <libxslt> --runtime-dir <libxml2>`).

## Guest libcurl

`scripts/build_alchemy_libcurl.ps1` builds curl 8.23.0 (curl license, MIT-style)
from the sources vendored in `third_party/curl` (checked against its
`PROVENANCE.md`; the source list is `lib/Makefile.inc`'s `CSOURCES`) into
`artifacts/alchemy-libcurl-arm64/libcurl.4.dylib`, with the install name
`/usr/lib/libcurl.4.dylib`, compatibility version 7.0.0 and current version
9.0.0, the versions cmake and cargo record. `runtime/libcurl/curl_config.h`
describes the profile: HTTP and FILE, IPv4 and IPv6, Unix sockets and the
threaded resolver over libSystem's getaddrinfo. There is no TLS backend (curl
removed Secure Transport in 8.15), so `https://` fails with
`CURLE_UNSUPPORTED_PROTOCOL`; there is also no zlib, IDN, HTTP/2 or HTTP/3.
Only the `curl_*` API is exported. curl's macOS initialisation calls
`SCDynamicStoreCopyProxies` once, as Apple's build does, so the library also
binds CoreFoundation and SystemConfiguration (served by `alchemy-fx`'s
framework providers). The script pins the libSystem imports. With this runtime
cargo starts (it initialises curl in a static constructor) and cmake binds its
curl calls.

## Runtime identity allow-list

A Mach-O whose install name lies under `/usr/lib` or `/System/Library` is
normally rejected, because those identities belong to Alchemy's host
providers. `include/alchemy/runtime_libraries.hpp` and
`src/alchemy/runtime_libraries.cpp` list the exceptions:

- **LLVM** (`scripts/build_alchemy_llvm.ps1`): `/usr/lib/libc++.1.dylib`,
  `/usr/lib/libc++abi.dylib`, `/usr/lib/libunwind.dylib` (declaration-only
  provider fallback when absent).
- **Expat** (`scripts/build_alchemy_expat.ps1`): `/usr/lib/libexpat.1.dylib`.
- **libxml2, libxslt, libcurl** (`scripts/build_alchemy_libxml2.ps1`,
  `scripts/build_alchemy_libxslt.ps1`, `scripts/build_alchemy_libcurl.ps1`):
  `/usr/lib/libxml2.2.dylib` (provider fallback), `/usr/lib/libxslt.1.dylib`,
  `/usr/lib/libexslt.0.dylib`, `/usr/lib/libcurl.4.dylib`.
- **Vendored `/usr/lib` runtimes** ([docs/ALCHEMY_OSS_RUNTIMES.md](../docs/ALCHEMY_OSS_RUNTIMES.md)):
  `/usr/lib/libffi.dylib` (`scripts/build_alchemy_libffi.ps1`),
  `/usr/lib/libsqlite3.dylib` (`scripts/build_alchemy_sqlite.ps1`),
  `/usr/lib/libicucore.A.dylib` (`scripts/build_alchemy_icu.ps1`).
- **Swift 6.2 runtime, overlays and frameworks** ([docs/ALCHEMY_SWIFT.md](../docs/ALCHEMY_SWIFT.md),
  `scripts/build_alchemy_swift.ps1`): `/usr/lib/swift/libswiftCore.dylib`,
  `libswiftDarwin`, `libswift_Concurrency`, `libswiftObservation`,
  `libswiftSynchronization`, `libswiftObjectiveC`, `libswiftCoreFoundation`,
  `libswiftCoreGraphics`, `libswiftFoundation`, `libswiftos`, `libswiftDispatch`,
  `libswiftOSLog`, `libswiftAVFoundation`, `libswiftCoreAudio`,
  `libswiftCoreMIDI`, `libswiftCoreMedia`, `libswiftCoreMediaIO`,
  `libswiftMetal`, `libswift_StringProcessing`, `libswiftUniformTypeIdentifiers`,
  plus `Combine.framework`, `CryptoKit.framework`, `SwiftUI.framework`, and
  `DeveloperToolsSupport.framework`.

Each entry names its upstream repository and build script. Alchemy searches
`--runtime-dir` paths first, then `ALCHEMY_RUNTIME_DIR`, then
[automatically discovered runtime directories](../include/alchemy/runtime_libraries.hpp).
`--no-auto-runtime` or `ALCHEMY_NO_AUTO_RUNTIME=1` disables the last step.

The loader and `doctor` accept a runtime file only when all of these hold:

- The file is found in a runtime directory. `--dylib-dir` and `@rpath` never
  serve Apple identities.
- The file name matches the install name.
- A `provenance.json` beside the file records the entry's upstream `source`.
- That `provenance.json` lists the file under `outputs` with its exact SHA-256.

Any other case fails with the requirement that was not met. The LLVM
and libxml2 identities stay declaration-only provider identities when no runtime
directory supplies them. Other missing runtime libraries fail as missing
dependencies.

Reference specifications: [LLVM vendor build instructions](https://libcxx.llvm.org/VendorDocumentation.html),
[LLVM ABI guarantees](https://libcxx.llvm.org/ABIGuarantees.html),
[LLVM license](https://llvm.org/LICENSE.txt).
