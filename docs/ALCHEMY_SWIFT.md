# Alchemy's guest Swift runtime

Alchemy runs the open-source Swift 6.2 runtime and standard library as ARM64
Mach-O code. Project overlays supply selected framework APIs. The
[Objective-C bridge](ALCHEMY_OBJC_CF.md) handles class metadata and
interoperability. See [SwiftUI hosting](#swiftui-hosting-and-binary-compatibility)
for the differences between compiling an app from source and loading a
precompiled one.

## Building on Windows

Build the [guest LLVM libraries](../runtime/README.md) first. The
[Swift builder](../scripts/build_alchemy_swift.ps1) needs their outputs,
the LLVM source checkout, a Swift 6.2 Windows toolchain, Mach-O LLD and
Python. From the repository root with the toolchain already available, run

```powershell
./scripts/build_alchemy_swift.ps1 -Fetch -Library all -Jobs 2
```

The script writes to `artifacts/alchemy-swift-arm64` by default. Give
`alchemy-fx` both runtime directories with separate `--runtime-dir` options.
For source and toolchain details see [acquisition and provenance](#acquisition-and-provenance).

An Objective-C client of Foundation can request Swift standard-library classes
even without direct Swift imports. A missing `Swift.Type` or `_TtCs…` name
triggers a lazy load of the verified guest `libswiftCore.dylib` when available.
The loader runs the library's initializers and retries class lookup before
consulting the guest class hook. Without the pack, Alchemy leaves the class
unresolved unless an existing hook supplies it.

Reconfigure the FX build after producing the libraries.
[CMake](../cmake/AlchemySwift.cmake) checks for the modules and libraries
at configure time. Its fixture targets also require an extracted toolchain
with `LocalApp/Programs/Swift/Toolchains/6.2.0+Asserts/usr/bin/swift-frontend.exe`
under `ALCHEMY_SWIFT_TOOLCHAIN_DIR` (default `artifacts/swift-toolchain`).
The standalone script also accepts a per-user installation.

## Original QLab audit

QLab 5.6.3 motivated the initial runtime design. The import counts and
estimates below describe that evaluation. They do not measure general Swift
compatibility.

These numbers come from `scripts/audit_alchemy_app.ps1`. See
[the QLab audit](ALCHEMY_QLAB_AUDIT.md) for the full per-image tables.

| Image | Swift type descriptors | Swift libraries (strong / weak) | Imported Swift-library symbols |
| --- | --- | --- | --- |
| `QLab` (main) | 9 (versus 840 Objective-C classes) | 5 strong: `libswiftCore`, `libswiftFoundation`, `libswiftDispatch`, `libswiftos`, `libswiftOSLog`. 16 weak: Darwin, ObjectiveC, CoreFoundation, CoreAudio, CoreMIDI, CoreMedia, CoreImage, QuartzCore, AVFoundation, Metal, IOKit, XPC, simd, Spatial, UniformTypeIdentifiers | 143 libswiftCore, 54 libswiftFoundation, 15 libswiftDispatch, 10 libswiftos, 2 libswiftOSLog, 1 each from the weak overlays, and 24 from `CryptoKit.framework`, which is Swift-only |
| SnoizeMIDI, Sparkle (with its helpers), Syphon, libndi | 0 | none | none |

QLab is almost entirely Objective-C: 840 classes and 30,904 methods. Its Swift code is a few files, with 9 nominal types and 522 defined Swift
symbols. It uses 24 CryptoKit entry points (ChaChaPoly seal/open, P521 key
agreement, HKDF over SHA512) and some Foundation bridging. QLab was built
with Xcode 26.2, which ships Swift 6.2. It still needs
a real Swift runtime, for two reasons:

* `libswiftCore` is a strong dependency, and Alchemy binds strong imports
  before execution. The project rule forbids empty stubs.
* The imports include more than runtime calls (`swift_retain`,
  `swift_allocObject`, `swift_dynamicCast`, `swift_getTypeByMangledNameInContext`,
  `swift_once`, `swift_updateClassMetadata2`, `swift_beginAccess`, ...). They
  also reference standard-library internals that the app's inlined code
  manipulates directly:
  * String's `_StringGuts`/`_StringObject` (`grow`, `copyUTF8`, `sharedUTF8`, `_foreignCount`)
  * `_DictionaryStorage.allocate/resize/copy` and `_HashTable.previousHole`
  * `_ContiguousArrayStorage`, `_CocoaArrayWrapper`, `_swiftEmptyArrayStorage`
  * the `Hasher` internals
  * `_stringCompareWithSmolCheck`, `_SwiftObject`, and protocol witness tables
    for `Hashable`, `Equatable` and `_ObjectiveCBridgeable`

Because the stdlib is `@frozen`/`@inlinable`, the app's code already contains
the stdlib's private object layouts. Any provider must therefore match the
layouts of Apple's ABI-stable stdlib bit for bit.

Swift concurrency is not used: there are no `swift_task_*` or
`swift_continuation_*` imports. Swift classes do exist, because the main
executable imports `_OBJC_CLASS_$__TtCs12_SwiftObject` and
`swift_updateClassMetadata2`. Alchemy's Objective-C runtime must therefore
accept Swift class metadata: the FAST_IS_SWIFT bits in `class_ro` data, the
Swift class-metadata tail, and `SwiftObject` as a root class.

## Licensing and provenance

The Swift project is open source under Apache 2.0 with the Runtime Library
Exception. That covers the compiler, the runtime (`stdlib/public/runtime`,
C++), the standard library (`stdlib/public/core`, Swift), Demangling,
SwiftShims, Concurrency, the Darwin/Platform overlay sources, and
`swift-corelibs-libdispatch` (which includes Dispatch's Swift overlay
sources). The build uses pinned revisions and records their provenance.

Alchemy supplies its own interfaces and implementations for the following
parts of the audited application profile:
* The Apple SDK, including `MacOSX.sdk` headers and module maps.
* The Apple-SDK overlays: `libswiftFoundation` (the Darwin build),
  `libswiftos`, `libswiftOSLog`, `libswiftAVFoundation`, `libswiftCoreAudio`,
  `libswiftCoreMIDI`, `libswiftCoreMedia`, `libswiftMetal`, and others.
* `CryptoKit`.

`swift-foundation` (Apache 2.0) is a useful reference for value-type
semantics. Its module names and mangling (`FoundationEssentials`) do not match
the `$s10Foundation...` symbols that QLab imports.

## Original design options

### (a) Build the open-source runtime and stdlib for `arm64-apple-macosx` on Windows

**What it takes**

1. **A Swift compiler at the same release tag as the stdlib sources.** The
   swift.org Windows x64 toolchain fits. It ships LLVM with the AArch64
   target, and Mach-O emission is target-independent in LLVM. `swiftc -c
   -target arm64-apple-macosx11.0` emits ARM64 Mach-O objects. Alchemy
   already links ARM64 Mach-O with `ld64.lld` and project-authored link stubs
   (`tests/fixtures/macos/link_*`).
2. **No Apple SDK for the core library.** The stdlib core (`-parse-stdlib
   -module-name Swift`) imports only `SwiftShims`. SwiftShims is shipped in
   the Swift repo and needs only Clang's builtin headers. This makes
   `libswiftCore.dylib` buildable SDK-free.
3. **A project-authored "Alchemy Darwin sysroot" for the runtime C++.** This
   replaces the SDK headers the C++ runtime includes: `<pthread.h>`,
   `<dlfcn.h>`, `<mach-o/dyld.h>`, `<mach/mach.h>`, `<malloc/malloc.h>`,
   `<os/lock.h>`, `<dispatch/dispatch.h>` (for `swift_once` →
   `dispatch_once_f`), `<objc/runtime.h>`, `<objc/objc-internal.h>`
   declarations, and `<crt_externs.h>`. These are declarations only, written
   from the published interfaces, following the existing convention of
   `runtime/include/` (project headers) plus `link_*.dylib` (link-only
   identities).
   * Swift's binary compatibility checks use the executable's SDK and
     deployment target. Alchemy reads them from the guest Mach-O load
     commands. It accepts both packed macOS versions and the seasonal
     release sets used by Swift on Apple Silicon. The loader also answers
     image-specific queries for loaded headers. See Apple's
     [dyld interfaces](https://github.com/apple-oss-distributions/dyld/blob/main/include/mach-o/dyld_priv.h),
     [platform release mapping](https://github.com/apple-oss-distributions/dyld/blob/main/mach_o/Platform.cpp)
     and the [guest ABI checks](../tests/sdk/stack_walk.c).
   * The same sysroot gets `module.modulemap` files.
   * Later, the Darwin overlay (`libswiftDarwin`, built from the Swift repo's
     `stdlib/public/Platform`) and project-authored overlays can import a
     small `Darwin`/`ObjectiveC`/`Foundation` Clang module.
4. **Our own build script, not the Swift CMake/build-script.** Cross-building
   Darwin stdlibs from a Windows host is not a supported upstream
   configuration. The script `scripts/build_alchemy_swift.ps1` would mirror
   the stdlib's CMake flags:
   * `-parse-stdlib`, `-enable-library-evolution`, `-library-level api`
   * the availability macros from `utils/availability-macros.def`
   * `-Xfrontend -enable-ossa-modules`
   * `gyb` expansion through the host Python 3.12.

   The runtime C++ (`stdlib/public/runtime`, `stubs`, `LLVMSupport`,
   `Demangling`, `SwiftObject.mm`, `ObjC bridging`) compiles with the
   toolchain's clang for `arm64-apple-macosx` with `SWIFT_OBJC_INTEROP=1`.
   `SwiftObject.mm` and the bridging `.mm` files are Objective-C++ and use the
   sysroot's project ObjC headers.
5. **Alchemy support, which is in-house work in any option:**
   * **dyld image callbacks.** `_dyld_register_func_for_add_image` with real
     `mach_header` pointers, plus `getsectiondata`. These are needed for the
     `__swift5_proto`, `__swift5_types` and `__swift5_replace` scans.
   * **ObjC runtime hooks** used by the Swift runtime:
     * `_objc_realizeClassFromSwift`
     * `objc_setHook_getClass`
     * `objc_addLoadImageFunc`
     * `_objc_setClassCopyFixupHandler`
     * `objc_readClassPair`
     * the `objc_debug_isa_class_mask` and `objc_debug_taggedpointer_*` data
       symbols, whose values must match Alchemy's object representation.
   * **Swift-class metadata in `objc_runtime.cpp`.** The runtime must
     recognise it and route `SwiftObject` retain/release to `swift_retain`.
   * **libSystem services:** `malloc_zone_*`, `malloc_size`,
     `os_unfair_lock`, `dispatch_once_f`, `__crashreporter_info__`. Most
     already exist; the doctor will list any that are missing.

**Expected result.** Building the pinned sources provides the standard
library layouts and witness tables. Each app's inlined assumptions still
need verification. The original implementation estimates were:

| Step | Work | Estimate |
| --- | --- | --- |
| S1 | Sysroot headers, module maps, link stubs, `build_alchemy_swift.ps1`, `libswiftCore` + `libswiftDemangle`-in-core, provenance | 1.5–2 agent-weeks |
| S2 | Swift fixtures built by the toolchain (classes, generics, protocols, casts, errors, String/Array/Dictionary) running under `alchemy-fx`, plus the dyld callbacks | 1 agent-week |
| S3 | Swift ⇄ ObjC interop: Swift classes in the ObjC runtime, `SwiftObject`, NSString/NSArray/NSDictionary bridging (`_bridgeToObjectiveC`, `_CocoaArrayWrapper`), the ObjC runtime hooks | 2 agent-weeks |
| S4 | `libswiftDispatch` (from `swift-corelibs-libdispatch/src/swift`) and `libswiftDarwin`/`libswiftObjectiveC` from the Swift repo | 0.5–1 agent-week |
| S5 | Project-authored overlays for the measured symbol sets: Foundation (54), os (10), OSLog (2), CryptoKit (24: ChaCha20-Poly1305, P-521 ECDH, HKDF-SHA512, bit-exact; backed by Windows CNG where it offers the algorithm and project code otherwise), and the single-symbol weak overlays. Written in Swift as modules named `Foundation`/`os`/`CryptoKit`, so the mangled names match, and compiled against the sysroot | 2 agent-weeks |

The initial estimate was about 7–8 agent-weeks, with the first QLab
benefit expected after S1–S3.

**Risks**
* **Flag drift.** Replicating the stdlib build flags exactly matters most;
  wrong flags change the ABI. Mitigation: compare the export list against the
  identity and symbol set the doctor reports for QLab, and add Swift fixtures
  from the same toolchain.
* **Apple-only exports.** Apple's `libswiftCore` may export symbols that
  open-source builds omit, for example back-deployment shims. The doctor
  shows any QLab still imports after S1.
* **Overlays need the ClangImporter.** Building the Foundation overlay
  requires the ClangImporter to see project ObjC declarations of
  `NSString`/`NSData`/`NSURL` with the right nullability and Swift names. A
  small header set exists already for fixtures. It grows with S5.

### (b) Implement the runtime C++ and the needed stdlib entry points ourselves

The runtime alone is around 60–80k lines of C++. It covers metadata
instantiation, value witnesses, generic metadata caches, protocol-conformance
lookup, dynamic casting, the type-by-mangled-name demangler, exclusivity
tracking, and ObjC interop. The imported stdlib symbols are not leaf
functions either. `_StringGuts.grow`, `_DictionaryStorage.resize` and
`Hasher._finalize` assume the exact private layouts of String (16-byte
`_StringObject` discriminators, small-string encoding, breadcrumbs, native
storage headers), of Dictionary and Set (`_RawDictionaryStorage` header,
bitmap words, seed, scale), and of SipHash-1-3 hashing. The app's inlined
code reads and writes the same bits.

A layout-exact reimplementation would amount to a manual port of the open-source
stdlib, with more risk and no licensing benefit, because the original is
Apache 2.0. **Rejected**, except for the in-house pieces that (a) also needs:
the dyld/ObjC hooks and the SDK overlays.

### (c) Other approaches

* **Host-native runtime.** fx maps guest VA to host VA, so a runtime compiled
  for x64 could in principle work on guest metadata. But every value-witness,
  vtable and closure call is guest ARM64 code with `swiftcc` (x20 self, x21
  error, x22 async context). The runtime makes these calls constantly, and
  `invoke_callback` round trips would dominate. The stdlib's Swift half is
  guest code in any case. **Rejected.**
* **Freestanding/minimal stdlib presets.** These include
  `stdlib_S_standalone_minimal_macho_x86_64` and the Embedded Swift mode.
  They drop ObjC interop and change the ABI (no library evolution, no
  runtime metadata in Embedded), so they cannot satisfy an Apple-built app.
  They are useful only as a smoke test that the toolchain cross-compiles to
  Mach-O. **Not a provider.**
* **Lazy failure stubs for Swift imports.** QLab would get past dyld, and the
  first Swift call would fail explicitly. This violates "empty stubs never
  count as support". `ALCHEMY_PROBE_MISSING` remains the diagnostic way to see
  how far Objective-C startup reaches before the first Swift call. **Not a
  provider.**

## Acquisition and provenance

The Swift guest runtime is built locally from pinned swift.org releases into
git-ignored `artifacts/` (never committed to the repository):

1. **Toolchain.** The builder looks for `swift-frontend.exe` and uses
   `clang.exe` from the same directory. If no frontend is found, the
   optional `-FetchToolchain` flag downloads the pinned Swift 6.2 Windows
   x64 installer, verifies its SHA-256 hash and runs a per-user install.
2. **Sources.** On a fresh checkout, `-Fetch` obtains
   [Swift](https://github.com/swiftlang/swift) and
   [libdispatch](https://github.com/swiftlang/swift-corelibs-libdispatch)
   under `artifacts/alchemy-swift-source/`. The builder verifies both
   `swift-6.2-RELEASE` commits even when reusing local sources.
3. **Outputs.** The full build records revisions, tool versions, local
   patches and hashes in `artifacts/alchemy-swift-arm64/provenance.json`.
   It copies `LICENSE.swift.txt`, `LICENSE.libdispatch.txt` and
   [third-party notices](../runtime/THIRD_PARTY_NOTICES.md) beside the
   libraries.

## Open-source stdlib modules beyond the core

Apps built with current SDKs link more of the open-source Swift stdlib than QLab does. Maccy 2.8.0 and Pika 2.0.2
(SwiftUI apps with min macOS 14.0) strongly link `libswift_Concurrency`, and Maccy also links `libswiftObservation`.
`build_alchemy_swift.ps1` builds these from the same pinned swift-6.2-RELEASE sources as the core. It uses the
core's Swift flags, minus the core's identity and its core-only optimizer flags, so the exported names match Apple's
builds of the same release:

| Identity | Sources | Notes |
| --- | --- | --- |
| `/usr/lib/swift/libswiftDarwin.dylib` | `stdlib/public/Platform`: Platform, TiocConstants, POSIXError, MachError, Darwin.swift.gyb, tgmath.swift.gyb | over the `Darwin` Clang module (`runtime/swift/include/AlchemyDarwin.h` → `runtime/include`) |
| `/usr/lib/swift/libswift_Concurrency.dylib` | `stdlib/public/Concurrency`, with the Darwin global executor (`DispatchGlobalExecutor.cpp`, `DispatchExecutor.swift`, `CFExecutor.swift`) | `SWIFT_CONCURRENCY_USES_DISPATCH`, async frame pointers, and its own copy of the threading package. The linker-support file is not built: it only redirects install names for back deployment |
| `/usr/lib/swift/libswiftObservation.dylib` | `stdlib/public/Observation` | the library behind `@Observable` |
| `/usr/lib/swift/libswiftSynchronization.dylib` | `stdlib/public/Synchronization`, with the Darwin `Mutex` | `Atomic` and `Mutex` |

A Mach-O detail: the C library's `FILE` is the complete `struct __sFILE` (BSD stdio's public layout). The Darwin
overlay's `stdin`, `stdout` and `stderr` getters mangle that name (`$s6Darwin6stderrSpySo7__sFILEVGvg`).

**What _Concurrency expects from the providers.** Measured with a guest async test (tasks, `async let`, task
groups, actors, `AsyncStream`, task-locals, cancellation, checked continuations and `MainActor`):
* `voucher_copy`, `os_unfair_recursive_lock_lock_with_options` and `os_unfair_recursive_lock_unlock`;
* `pthread_getspecific`/`pthread_setspecific` on the statically reserved Swift keys 100–109
  (`__PTK_FRAMEWORK_SWIFT_KEY0-9`) without `pthread_key_init_np`;
* Swift classes, including actors, whose `class_ro` sets RO_FORBIDS_ASSOCIATED_OBJECTS (0x400);
* `dlsym` on a handle from `dlopen(".../CoreFoundation.framework/CoreFoundation", RTLD_NOLOAD)` (the CFRunLoop main
  executor);
* `dispatch_time_t` deadlines in nanoseconds. Alchemy's
  [Mach timebase](../src/alchemy/darwin/libsystem/misc/support.cpp) is 1/1.
  The build patches a generated copy of `DispatchGlobalExecutor.cpp` to
  select nanoseconds instead of the upstream arm64 conversion of 125/3.

The libSystem, libdispatch and Objective-C runtime providers own these items.

## Swift API under a provider's identity (companions)

Apps built for macOS 14 and later bind Foundation's Swift overlay names
(`$s10Foundation...`) through `Foundation.framework`'s ordinal, while older
apps (QLab, min macOS 11) bind them through `/usr/lib/swift/libswiftFoundation.dylib`.
Foundation.framework is a host provider, so the loader gives it a
companion: the runtime identity libswiftFoundation (`companion_identity()`
in runtime_libraries.cpp).

* **Lazy.** An image loads the companion only when one of its imports from
  the provider is a Swift-mangled name the provider lacks (a C or Objective-C
  name it lacks, such as a feature probe, never loads it). It's loaded from the runtime
  directories during the dependency load, provenance-checked like any
  runtime identity, and initialized before the image. Processes without
  such an import are unchanged.
* **Order.** Lookups through the provider identity (binding, re-exports,
  flat namespace, `dlsym`) ask the provider first, then the companion, and
  only then the diagnostic probe. `dlsym` on a provider handle that misses
  loads the companion as a `dlopen` would.
* **Absent companion.** The names stay unresolved, or weak-null, as before.
* **Doctor.** `doctor --deps` reports the names a companion serves as
  `guest` under the companion's identity.

## Combine

`/System/Library/Frameworks/Combine.framework/Versions/A/Combine` is built
from OpenCombine (MIT, `third_party/opencombine/`) by `build_alchemy_swift.ps1`
as the resilient module `Combine`, so the names apps import match:
- `scripts/vendor_opencombine.py` produces the vendored tree from the release
  archive. It removes the documentation comments, renames `OpenCombine.`
  qualifiers to `Combine.`, and drops `@inlinable`. `PROVENANCE.md` records
  the hashes.
- `runtime/swift/combine/` holds the project's own additions, written from
  the documented API. The first is `Publishers.MergeMany`, which OpenCombine
  lacks.
- The C++ lock helpers compile with exceptions, which they catch at the C
  boundary.

Maccy 2.8.0 and Pika 2.0.2 import 63 distinct names from Combine, and the
framework defines all of them. Ice 0.11.12 adds 15, which are now provided:
- `runtime/swift/combine/MergeCombineLatest.swift` adds `Publishers.Merge`,
  `Merge3`, `Merge4` and `CombineLatest`, `Publisher.merge(with:)` for another
  publisher type, and `combineLatest(_:)`, over `MergeMany`.
- `Publisher.encode(encoder:)` is OpenCombine's, which states its
  `Output: Encodable` requirement on the method; Combine states it on the
  extension. The same function is exported under Combine's name as a linker
  alias.

Not provided yet (OpenCombine lacks them, and no measured app imports them):
`Publishers.CombineLatest3`/`4`, `Merge5`-`8`, `Retry`, `Throttle` and
`CollectByTime`.

Guest test: `alchemy_swift_combine` (`tests/fixtures/macos/swift_combine.swift`),
registered once the runtime directory has Combine. `collect()` and `reduce`
need the Objective-C metadata reader to accept the zero-size ivar entries of
runtime-instantiated generic Swift classes. The Foundation side of Combine (the
`NotificationCenter`, `Timer`, `URLSession` and KVO publishers) belongs to
Foundation's Swift overlay, the companion described above.

## Foundation's value types and the ObjectiveC overlay

`runtime/swift/overlays/Foundation` implements selected Swift APIs over the
Foundation provider's classes. The original Pika 2.0.2 import audit found
definitions for all 123 names it requested. The overlay also includes
APIs exercised by other applications.

- `Notification` (bridged to NSNotification), and the Combine publishers
  `NotificationCenter.Publisher` and `Timer.TimerPublisher`, with
  `RunLoop.SchedulerOptions`. libswiftFoundation therefore builds after
  Combine and links it.
- `CharacterSet`, `UUID`, `URLComponents`, `URLQueryItem` and `IndexSet`.
  File URLs support relative construction and requests for names, paths,
  sizes, file kinds, creation dates and modification dates. A relative URL
  such as `URL(string: "stdin")` can have no scheme or base.
- `Date.distantFuture`, Date's `Codable` conformance and `TimeZone` queries
  through the provider's `NSTimeZone`. Time zone data depends on the host.
- Data's file I/O, slice indices, copy-on-write mutation and iterator copies.
  Several storage entry points are called directly by precompiled Swift code.
- `JSONEncoder` and `JSONDecoder` are written in Swift. The encoder supports
  snake case and custom coding keys while preserving String dictionary keys.
  Dates use their own `Codable` form, Data codes as base64, URL as its
  absolute string, and `/` is escaped unless `.withoutEscapingSlashes` is set.
- Key-value observing by key path (`observe(_:options:changeHandler:)`,
  `NSKeyValueObservation`, `willChangeValue`/`didChangeValue(for:)`) over the
  provider's KVO.
- String formatting, search, comparisons, splitting and NSRange conversions.
  `String(contentsOf:)` defaults to UTF-8 and recognizes UTF-8, UTF-16 and
  UTF-32 byte-order marks. The encoding-specific overload rejects invalid
  UTF-8. Also available are `CustomNSError`, `NSLog`,
  `NSLocalizedString`, `LocalizedStringResource`, and NSNumber bridging for
  Bool, Int, Float and Double.
- An NSString used as an `AnyHashable` (a bridged userInfo key, for example)
  compares and hashes as its String.
- `NSFastEnumerationIterator` borrows the entries supplied by an `NSSet`.
  The `swift_foundation` guest checks successful and rejected set conversions
  and copying an iterator across enumeration batches. Existing Swift guest
  packs need their Foundation overlay rebuilt for these checks. Run
  `scripts/build_alchemy_swift.ps1 -OverlayOnly Foundation -OutputDirectory <pack>`
  against a full Swift pack. The `swift_cf_collections` set checks use the
  host CoreFoundation bridge and work with the earlier overlay.

`/usr/lib/swift/libswiftObjectiveC.dylib` is the project's own ObjectiveC
overlay. It defines `Selector`, a single `OpaquePointer` with C `SEL`'s layout,
and NSObject's `Equatable` and `Hashable` over `-isEqual:` and `-hash`. It
builds before every other overlay, since its module changes how they import
`SEL`. A build of every overlay before and after it shows identical exports
apart from the intended additions.

`libswiftos` adds `os_log(_:dso:log:type:_:)` and
`os_log(_:dso:log:_:_:)` with `OSLog.default`. The message and its arguments
reach libSystem's `os_log_with_args` as a C `va_list`, which formats them
(`%@` and the `{public}`/`{private}` annotations included). The CoreMedia
overlay adds `CMSampleBuffer.imageBuffer`.

The `alchemy_swift_foundation` [guest](../tests/fixtures/macos/swift_foundation.swift)
also exercises `NSHashTable.weakObjects()` with Swift-allocated objects. The
Objective-C runtime calls the object's own weak retain operation. Swift then
calls `objc_destructInstance` before freeing an object that has weak observers.

## Running a precompiled macOS CLI

SwiftFormat is an open-source command-line tool that formats Swift source
and checks it for style problems. The [SwiftFormat check](../scripts/apps-wave/verify_swiftformat.py) uses a
local copy of the unmodified [SwiftFormat 0.64.5 command-line executable](https://github.com/nicklockwood/SwiftFormat/releases/tag/0.64.5).
It exercises the ARM64 slice on Windows. The executable is supplied separately.
After a full Swift build, rebuild the affected overlays and run the check
from the repository root with an up-to-date FX executable.

```powershell
./scripts/build_alchemy_swift.ps1 -Library all -OverlayOnly Foundation,Dispatch -Jobs 1
python.exe -I scripts/apps-wave/verify_swiftformat.py `
  --alchemy build-fx/Release/alchemy-fx.exe `
  --runtime artifacts/alchemy-llvm-arm64 --runtime artifacts/alchemy-swift-arm64 `
  --swiftformat C:/tools/swiftformat
```

The check formats a Swift struct from standard input and a file, checking
import order, indentation, operator spacing and implicit returns. On Windows
it checks that the original file creation date survives formatting within two
microseconds. It also checks that malformed input is returned unchanged with
exit status 70 and the expected source location. It then uses a
parent `.swiftformat` file and two nested source files in a temporary directory.
It checks diagnostics and exit status before and after formatting, compares
file contents byte for byte and confirms that a text file is left alone.
Cache writes and automatic runtime discovery are disabled. The check uses
only the directories supplied with `--runtime`. This covers a small project, leaving other rules,
project layouts, cache handling and the GUI application untested.

## OBS's overlay members: CoreFoundation, CoreMediaIO, CoreMedia, Foundation

OBS Studio's Metal renderer and its camera extension bind these. All are
written from Apple's public documentation.

- `/usr/lib/swift/libswiftCoreFoundation.dylib` is new. It defines `CGFloat`
  (a wrapper over Double), which mangles under CoreGraphics, where apps expect
  it (`@_originallyDefinedIn`). It also defines `_CFObject`, whose `==` and
  hashing are `CFEqual` and `CFHash`. It builds right after the ObjectiveC
  overlay, so every overlay that imports CoreFoundation sees it. CGFloat's
  comparisons call Double's `isEqual(to:)` and `isLess(than:)` by name:
  written as `native < native`, Swift's implicit Double-to-CGFloat conversion
  resolves the operator back to CGFloat's own, an endless loop.
- `/usr/lib/swift/libswiftCoreMediaIO.dylib` is new. It adds the
  camera-extension classes' Swift members over their Objective-C properties:
  `CMIOExtensionStreamFormat`'s initializer and `validFrameDurations`;
  `CMIOExtensionStreamProperties.activeFormatIndex`, `frameDuration`,
  `sinkBufferQueueSize` and `sinkBuffersRequiredForStartup`; and
  `CMIOExtensionDeviceProperties.transportType`. The optional integers are
  NSNumbers, and the CMTimes are CMTime dictionaries
  (`CMTimeCopyAsDictionary`, `CMTimeMakeFromDictionary`).
- CoreMedia declares `CMTime` and `CMTimeRange` as typedefs of anonymous
  structs, as published, so Swift names them by the typedef: `CMTime` is the
  type alias `__C.CMTime`, as in apps' symbols. Its exports were the struct
  form, which no app binds. New: `CMSampleBuffer.presentationTimeStamp`,
  `CMFormatDescription.MediaSubType` and `mediaSubType`.
- Foundation adds `StringProtocol.cString(using:)`: the bytes and a
  terminating NUL, or nil when the string can't be encoded. It also adds
  `NSDictionary(dictionaryLiteral:)`.

The link stubs bind CoreFoundation's `CF*` C names to CoreFoundation.framework,
as they bind `CM*` names to CoreMedia.framework. Each overlay's weak autolink
references (`__swift_FORCE_LOAD_$_<library>`, one per module it imports,
transitively) bind to that library once the build has made it, rather than
to the libSystem stub.

The Dispatch overlay adds the timer source the camera extension uses:
`DispatchTimeInterval`, `DispatchSource.TimerFlags` (`.strict`),
`DispatchSource.makeTimerSource(flags:queue:)` and
`DispatchSourceTimer.schedule(deadline:repeating:leeway:)`, over libdispatch's
timer source type and `dispatch_source_set_timer`. An infinite interval means
the timer fires once.

`DispatchGroup()` uses the guest dispatch runtime. The Swift overlay
supports `enter()`, `leave()`, `wait()` and `wait(timeout:)`. The generic
`DispatchQueue.sync(execute:)` runs on the target queue and returns the
closure's value or rethrows its error. `DispatchTimeoutResult` is a frozen
enum so precompiled ARM64 callers receive the result in `w0`.

Guest tests: `alchemy_swift_overlay_members`
(`tests/fixtures/macos/swift_overlay_members.swift`) and `alchemy_swift_dispatch_timer`
(`tests/fixtures/macos/swift_dispatch_timer.swift`).

## SwiftUI hosting and binary compatibility

`/System/Library/Frameworks/SwiftUI.framework/Versions/A/SwiftUI` is built
from [Alchemy's SwiftUI sources](../runtime/swift/swiftui/). The Pika 2.0.2
audit found exports for all 890 SwiftUI names it bound. This measured symbol
resolution only. Many declared members still stop with an explicit
unimplemented-API or unverified-layout diagnostic.

`App.main` builds the app and its scene tree, installs an
`NSApplicationDelegateAdaptor`'s delegate, opens the first `Window` or
`WindowGroup`, and runs `NSApplication`. A `Settings` scene starts closed.

### Views compiled with this module

Use `AlchemySourceApp` only when **all** SwiftUI code in the process,
including plugins, is built against the same Alchemy module. It opts into
local frozen layouts before the app's property wrappers initialize. An
AppKit client can instead call `AlchemySwiftUI.enableSourceLayouts()` on
the main thread before constructing its first view. This is a process-wide
opt-in. Never use it to bypass the layout checks of a precompiled app.

```swift
import SwiftUI

struct Counter: View {
    @State private var count = 0
    var body: some View {
        HStack(spacing: 8) {
            Text("Count \(count)")
            Button("Add") { count += 1 }
        }.padding(12)
    }
}

@main struct Example: AlchemySourceApp {
    var body: some Scene { WindowGroup("Counter") { Counter() } }
}
```

`NSHostingView` and `NSHostingController` build AppKit subviews. The host
uses the measured sizes of labels, buttons, checkboxes and NSImage views.
Stacks place them in AppKit's bottom-up coordinates. Frame changes reuse
the measured tree. State changes rebuild it, keeping state by view type,
structural path and ForEach identity. Target/action batches a button's
writes. Observed and environment objects subscribe to Combine's
`objectWillChange` and schedule refresh on the main actor.

An explicit `.id()` contributes to the identity of the hosted subtree.
Changing it starts fresh state and observations. The zero-, one- and
two-argument forms of `.onChange` compare the current value with the one
stored for that identity. The zero- and two-argument forms support
`initial: true`. Observers run after the view tree is built, so state writes
inside a callback schedule another refresh.

With an existing full Swift build, run
`./scripts/build_alchemy_swift.ps1 -OverlayOnly Foundation,Dispatch -Jobs 1`
in PowerShell to rebuild those overlays against the installed dependencies.
You can select `SwiftUI` the same way or use `-SwiftUIOnly`. This mode
reuses the built Swift modules and the Combine helper module map under
`obj/`. It updates provenance for the selected libraries. Reconfigure CMake
before building `alchemy_swift_swiftui_app_fixture` if the previous build
predates the hosting implementation.

Supported containers include H/V/Z stacks, groups, optional and conditional
views, ForEach, ScrollView and eager unselected lists. Supported modifiers
include padding, fixed and flexible frames, fixedSize, offset and disabled.
Text is plain. Localized keys use their literal text. Controls need text
labels. List selection, arbitrary custom layouts, styled text, animations,
additional window management and general scene composition remain incomplete.
The host rebuild replaces views, so scroll position and control focus can
reset on refresh.

### Precompiled applications

The 27 types Apple documents as `@frozen` that Alchemy declares (State,
Binding, Text, Color, AnyView, Transaction, Environment, ModifiedContent,
TupleView, EdgeInsets, Spacer, Image, ObservedObject, EnvironmentObject,
FocusState, EmptyView, HStack, VStack, StateObject, GestureMask, AnyGradient,
UnevenRoundedRectangle, RectangleCornerRadii, GraphicsContext, LinkShapeStyle,
EquatableView and Path) are frozen here too. The frozen enums Edge,
Visibility, HorizontalEdge and VerticalEdge carry their documented cases. Apps compiled against Apple's SwiftUI
build, pass and return them by Apple's stored layout, which no public document
gives. Until the layout survey and probe establish a type's layout from an
app's own Swift metadata and compiled code, each of its members stops at entry:
"SwiftUI: <Type>'s stored layout is not established yet". The stop runs before
anything touches the layout or a result pointer, so no member ever runs on a
guessed layout. Their stored fields are placeholders until then.

`ALCHEMY_SWIFTUI_LAYOUTS=report` runs the layout survey at `App.main`, before
the app is built.
- It walks the main executable's `__swift5_types` and calls each non-generic
  struct's metadata accessor.
- It enumerates the struct's fields with the runtime's own field enumeration.
- For every field typed as one of the 27 types, it reports the room the app
  gives it, with the container's size, value-witness flags and extra
  inhabitants, on standard error as `SwiftUI layout:` lines.
- Only structs the compiler laid out (static field offsets) are evidence of
  Apple's layouts; the report marks the ones the runtime lays out.
- The survey reads data and calls nothing in the app except metadata accessors.
- Classes are not surveyed: SwiftUI's values live in views, which are structs.

`ALCHEMY_SWIFTUI_LAYOUTS=verify` compares a compiler-laid-out wrapper's
size, alignment, copy and move flags, and extra-inhabitant count with the
Alchemy field type. It only compares wrappers with one stored field at
offset zero. It reports matching metadata as `consistent`, differences as
`divergent` (container value first) and runtime or multiple-field layouts
as `inconclusive`. It skips incomplete reflections and excludes nested
types such as `FocusState<Bool>.Binding` from the enclosing type's results.
This check calls no copy or destroy witnesses. A matching shape cannot
establish field order or ownership, so no layout guard is relaxed.

The [survey fixture](../tests/fixtures/macos/swift_layout_survey.swift)
checks these classifications using Alchemy-compiled wrappers, including
one with deliberately different alignment. With the hosting overlay present,
build `alchemy_swift_layout_survey_fixture` and run the
`alchemy_swift_layout_survey` CTest. To use the mode in another app,
rebuild the installed overlay with
`scripts/build_alchemy_swift.ps1 -Library all -SwiftUIOnly`.

Sizes don't say which word of a type holds what. `ALCHEMY_SWIFTUI_LAYOUTS=probe`
answers that from the app's own compiled copy and destroy code.
- It takes each struct the compiler laid out whose only field of the 27 types
  is a probed type, and whose other fields are zero-safe. Zero bytes are a
  valid value of plain data, a class reference or a function (null), an
  Optional of either (nil), and a struct of only such fields, checked
  recursively. A skipped container names the field that isn't zero-safe.
- For a struct of several fields, it reports the struct's and the other
  fields' extra-inhabitant counts. A struct's come from the first field with
  the most, so the counts say whether the probed field can supply them.
- In one word of that field at a time, with every other byte zero, it places a
  probe object. It copies the struct with the app's `initializeWithCopy` value
  witness and destroys the copy with its `destroy` witness.
- It reports, per word, whether the copy and the destroy retained or released
  the probe object, by Swift or by Objective-C reference counting, and whether
  the copy's bytes match.
  - The probe object is an NSObject subclass, so an Objective-C retain shows in
    its `-retainCount`.
  - Its first stored property sits where a native Swift object keeps its inline
    reference counts, so a Swift retain shows there.
- It calls nothing in the app except metadata accessors and those two witnesses.
- It probes ObservedObject, Binding and EnvironmentObject.
- For a one-field struct, it also calls the app's own enum-tag witnesses
  (`storeEnumTagSinglePayload`, `getEnumTagSinglePayload`), to find which word
  an absent Optional zeroes (below).

Established layouts, each from the evidence named here:
- ObservedObject: 16 bytes, 8-aligned. The first word is 8 bytes of plain data,
  and the second is the observed object's reference. Evidence (Pika 2.0.2,
  `ColorPickCrosshair._viewModel`, an `ObservedObject<ColorPickOverlayViewModel>`
  at offset 8 of a 24-byte struct, same result in two runs):
  - word 0: copy +0, destroy +0, bytes copied as they are;
  - word 1: copy +1, destroy −1;
  - the survey: room 16 in all 17 compiler-laid-out fields, and a one-field
    struct of size 16, alignment 8, non-POD and bitwise-takable, with 2³¹−1
    extra inhabitants (a reference's).
  What the first word means isn't known; Alchemy's is 0. A second container
  agrees: `UpdateControl._driver`, whose observed object uses Objective-C
  reference counting, gives word 0 nothing and word 1 an Objective-C
  retain and release.
  The enum-tag witnesses agree too: for `UpdateControl`, storing an
  Optional's empty case zeroes word 1 and reads back as empty.
- Binding: two Swift references, then the Value.
  - Word 0 is a reference with fewer extra inhabitants than word 1, so an
    Optional one.
  - Word 1 supplies the Binding's extra inhabitants.

  Alchemy keeps a shared empty object in word 0, the getter and setter in word
  1, and in the Value the value the getter gave when the binding was made.
  Evidence (Pika's `WindowAccessor._window` and `SplashWindowAccessor._window`,
  each a `Binding<Optional<NSWindow>>` filling a 24-byte one-field struct, the
  same in both and in two runs):
  - word 0: Swift copy +1, destroy −1;
  - word 1: Swift copy +1, destroy −1;
  - word 2: Objective-C copy +1, destroy −1 (the NSWindow value);
  - the app's `storeEnumTagSinglePayload` for an Optional's empty case zeroes
    word 1 and nothing else. `getEnumTagSinglePayload` reads that back as
    empty, and a stored payload case back as payload;
  - `Binding<String>` has room 32: 16, plus the String's 16.
- The other 25 types remain unverified for precompiled applications.

Partial evidence, not yet enough to remove a stop:
- EnvironmentObject: 16 bytes. Word 0 is the object's reference and word 1 is
  8 bytes of plain data, the reverse of ObservedObject. Pika's
  `CopySettingsSection._eyedroppers` and `AppearanceSection._eyedroppers`
  agree:
  - word 0: Swift copy +1, destroy −1;
  - word 1: nothing, bytes copied as they are.
- So word 0 supplies the extra inhabitants, but how many is unknown: 2³¹−1
  for a non-optional reference, 2³¹−2 for an Optional one. That decides
  whether an absent `Optional<EnvironmentObject>` is word 0 = 0 or 1.
- Both containers have several fields, and their counts tie (2³¹−1 each), so
  the tag probe, which needs a one-field struct, can't run on them.
  EnvironmentObject keeps its stop until an app has a one-field struct for it.

For the enum-tag probe (one-field structs only), every word of a buffer holds
the probe object's address. The probe stores the payload case and reads the
tag back, then stores the one empty case, and reports the words that changed
and the tag read back. Nothing is retained or released.

ForEach is declared in Apple's SwiftUICore module and its `create(_:id:content:)`
in SwiftUI. That name has an extension context one module can't produce, so it
is exported as a linker alias of our same method.

The Ice 0.11.12 audit also found exports for all its SwiftUI imports, including gestures, scenes and
windows, list and split views, styles, shapes, graphics contexts and the
modifiers it uses (`runtime/swift/swiftui/Surface.swift` and
`runtime/swift/swiftui/Resources.swift`). The protocols gain the requirements apps' conformances
name, with defaults: Scene's `_makeScene`, Shape's role, layout direction
behaviour and sizing, the button and toggle styles' `makeBody`, the variadic
roots' list entry points, and `CoordinateSpaceProtocol.coordinateSpace`. Maccy
2.8.0 had 190 unresolved names at the time of that audit.

Pieces it builds on:
- Three more libraries, each with an identity row:
  - `libswift_StringProcessing` has `RangeReplaceableCollection.trimPrefix(while:)`
    (no Regex yet);
  - `libswiftUniformTypeIdentifiers` has `UTType` as an identifier, with the
    well-known public types and their filename extensions. Conformance and
    other extensions need the system's type database, and stop;
  - `DeveloperToolsSupport.framework` has `ColorResource` and `ImageResource`.
- Dispatch makes `DispatchQueue` a Combine `Scheduler`.
- Foundation adds `LocalizedError`.
- `libswiftCoreGraphics` adds CGColor's `black`/`white`/`clear`/`components`,
  `Equatable` and `Codable` for CGPoint and CGSize, and `Equatable` for CGRect.
  It also adds `CGPathFillRule`, `CGContext.draw(_:in:byTiling:)` and
  `CGRect(dictionaryRepresentation:)`. `CGPath.union(_:using:)` needs path
  boolean operations, and stops.
- `runtime/swift/include` gains Clang modules for Swift builds:
  - `CoreGraphics/CoreGraphics.h` layers `runtime/include/CoreGraphics` over
    this directory's CoreFoundation;
  - `AppKit/AppKit.h` declares the AppKit classes the overlays use.

The link stubs bind those AppKit classes to AppKit.framework, read from the
header's `@interface` names, and CoreGraphics' `CG*`/`kCG*` names to
CoreGraphics.framework.

Guest test: `alchemy_swift_swiftui_app` (`tests/fixtures/macos/swift_swiftui_app.swift`).
Rebuild the guest runtime with `scripts/build_alchemy_swift.ps1 -Library all`
and reconfigure CMake before running it. With the hosting overlay, the test
checks AppKit control values, state and binding updates through actual
clicks, nested layout and resize, scrolling/list content, images, environment
objects and disabled controls. It also checks native view reuse across keyed
reordering, coordinator cleanup, model updates through `@Published` and
`.onChange` delivery across value and identity changes.
Older runtime directories retain the launch test only.

Source-built apps opting into `AlchemySourceApp` can use `@Environment` and
`@StateObject` with the hosting overlay. A model survives updates while its
view keeps the same identity. Changing identity creates a fresh model.
`NSViewRepresentable` keeps the view and coordinator together, calls
`updateNSView` on each render and calls `dismantleNSView` on removal. Sizing
currently asks for an unspecified proposal and falls back to the native
frame. The source layout opt-in does not establish ABI compatibility with
these property wrappers in precompiled Apple SwiftUI binaries.
