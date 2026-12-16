# Alchemy Objective-C and CoreFoundation profile

This guide covers the object runtime shared by the reference engine and
Alchemy FX. Alchemy supplies independently authored providers for
`/usr/lib/libobjc.A.dylib`, CoreFoundation's `Versions/A` identity, and
Foundation's `Versions/C` identity. For additional services available to
FX guests, see the [provider guide](ALCHEMY_PROVIDERS.md).

No Apple SDK, runtime binary, framework payload, or implementation is required
to build or run the authored workloads. Alchemy uses Transmute's execution,
checked memory, callback and worker interfaces.

## Objective-C

The runtime registers ordinary ARM64 classes and metaclasses, superclass
relationships, ivars, selectors, methods, and categories from relocated Mach-O
metadata. It accepts pointer method lists and direct or indirect signed-relative
small method lists. Metadata addresses, extents, counts, instance sizes, and
implementation ranges are checked before registration. Nonlazy class and
category `+load` methods run once after binding and final permissions, before
C constructors. Class `+initialize` runs on first use, including inherited
implementations for subclasses, with coordination between workers.

`objc_msgSend`, `objc_msgSendSuper`, and `objc_msgSendSuper2` use authored ARM64
tail dispatchers. Lookup preserves integer arguments, SIMD arguments, the
indirect-result register, the original stack, and the return address. A guest
implementation therefore receives its original calling convention. Nil
messages return zero in integer and floating-point return registers. An
indirect structure result from a nil receiver is not promised by this profile.

For modern ARM64 executables, ordinary instances can store a 47-bit class
pointer (`0x00007ffffffffff8`, matching macOS `libswiftCore`'s `SWIFT_ISA_MASK`),
inline 8-bit retain count (storing the unspilled total, with bit 55 marking
sidetable overflow), weak reference, and association flags in the first word
(C++ destructor presence is tracked on the class rather than in a dedicated bit).
The runtime keeps the full count across overflow and class changes. Both the
ARM64 messenger and host lookup recognize the packed format. Class objects,
Blocks, Swift classes (including `SwiftObject`), `OS_object` subclasses and
classes outside the encodable 47-bit address range keep raw pointers. The main executable
can opt out with a `__DATA,__objc_rawisa` section or
`OBJC_DISABLE_NONPOINTER_ISA=YES`. An SDK version before macOS 10.11 also
selects raw pointers. `OBJC_PRINT_RAW_ISA=YES` reports the reason. This
layout covers ordinary arm64, without arm64e pointer authentication.

The subset includes class, selector, method and ivar queries; dynamic class
registration; method addition and replacement; instance allocation; strong
ARC helpers; retain/release; and per-thread autorelease pools. `NSObject`
provides allocation, initialization, ownership, class queries, equality,
hashing, and basic selector/inheritance checks. Native method type encodings
use the target ARM64 types, including boolean `B`.

Class/category registration and selector patching are transactional. Failed
registration restores previous category methods and selector values before
the loader removes new mappings. Closed plugin modules remain resident, so
reopening does not repeat `+load`. Per-thread cleanup drains destructor-created
autoreleases too; excessive cleanup fails explicitly at 65,536 releases.

The [debugger interface](../runtime/include/objc/objc-gdb.h) exposes
`gdb_objc_realized_classes`, a generation counter and a copy of the
realized class list. Lookup and iteration use the runtime's read-only,
string-keyed [NXMapTable](../runtime/include/objc/maptable.h). The list
omits pending Swift metadata and does not invoke lazy name hooks. For
duplicate names, the first registered definition wins. Disposing that
definition or rolling back its image promotes the next surviving one.

The private `_objc_map_images` and `_objc_load_image` entry points accept
anonymous, metadata-only headers containing a class list and optional zero
image flags. The classes and metaclasses must belong to one loaded guest
image. Registration checks method addresses against executable guest
ranges, delivers image callbacks and removes borrowed records when their
owner rolls back. The [metadata tests](../tests/alchemy_objc_metadata_tests.cpp)
cover a partially invalid batch, a late observer and address reuse.
Additional segments, named mappings and in-memory category lists are
outside this subset.

A retain or release of an object during its own destruction changes nothing, as
with objc4: Swift's `-dealloc` thunk for a Swift subclass of an Objective-C
class retains `self` before its deinit consumes it. A weak load of such an
object fails.

The [runtime](../src/alchemy/objc_runtime.cpp) also supports declared
protocols, associated objects, weak references, Blocks, tagged pointers
and copying property setters. For Swift classes with a metadata initializer,
the [decoder](../src/alchemy/objc_metadata.cpp) waits for the completed
layout before reading ivar offsets. The runtime can resolve lazy class
references and attach categories after resolving a Swift stub. See the
[Swift guide](ALCHEMY_SWIFT.md) for the separate guest libraries and
precompiled layout constraints.

## CoreFoundation values

| Family | Implemented behavior |
| --- | --- |
| Ownership and identity | Retain/release/count, type IDs, equality, hashing, allocator query, object and type descriptions |
| Strings | Creation from C strings, bytes and UTF-16 characters; copy/substrings; length and character access; comparison; checked UTF-8, ASCII and UTF-16 conversion; compiler constant strings |
| Data | Immutable and mutable creation/copy, byte access, append, replace, delete and resize; writes through mutable guest byte pointers are observed |
| Numbers and booleans | Signed integer and floating-point creation/conversion, comparison, singleton booleans, NaN and infinity constants |
| Arrays | Immutable/mutable creation and copy, access, membership, insertion, replacement and removal |
| Dictionaries | Immutable/mutable creation and copy, lookup, membership, enumeration, add/replace/set and removal |
| File URLs | POSIX file-path creation, absolute resolution, filesystem representation, directory flag, URL string and path access |

Strings use UTF-16 code units for lengths and indexes. UTF-8 decoding rejects
overlong sequences, encoded surrogates and invalid scalars. Partial UTF-8
conversion does not split a surrogate pair. C string APIs accept UTF-8 and
ASCII; UTF-16 bytes use the byte/character APIs. Stable guest string storage
belongs to its object. Constant strings are checked, adopted without changing
read-only image bytes, and kept immortal for the process lifetime.

Arrays and dictionaries support standard CF-type callback records and null
callbacks. Standard callbacks retain children and use the authored equality
and hash behavior; null callbacks treat values as opaque pointers. Container
copies preserve child identity and ownership. Dictionary key comparisons occur
outside mutation locks, with revision checks before committing an update.
Callers must break ownership cycles and coordinate their shared mutable data.
Custom callback support varies by container. See the
[CoreFoundation provider](../src/alchemy/darwin/corefoundation/README.md)
for allocator callbacks and collection-specific limits.

Type IDs and hashes are authored values; callers must obtain type IDs through
the corresponding query functions. Descriptions are authored text, with bounded
traversal. These values are not hardcoded Apple private representations. File
URLs use the Alchemy path namespace and file services. In FX builds the
[network provider](../src/alchemy/darwin/network/README.md) extends CFURL
and NSURL with network URL handling. Parsing a URL does not grant network
access.

## Foundation value bridge

`NSString`, `NSNumber`, `NSData`, `NSArray`, and `NSDictionary` provide common
factories, initializers, accessors, equality, hashing, and copies over the same
CoreFoundation object registry. CF-to-Objective-C casts preserve the guest
address and ownership. Compiler string literals and runtime-created strings
work through both interfaces. `NSClassFromString`, `NSSelectorFromString`,
`NSStringFromClass`, and `NSStringFromSelector` are included.
A string, array or dictionary implemented by guest code (an instance of a guest
class that inherits from `NSString`, `NSArray` or `NSDictionary`, as Swift's
bridged strings and collections are) joins the registry when CoreFoundation
first meets it: a forwarding record whose retain and release are the object's
own, with its contents read through the class cluster's primitive methods
(`-length`/`-getCharacters:range:`, `-count`/`-objectAtIndex:`,
`-count`/`-keyEnumerator`/`-objectForKey:`) and checked again at each lookup
(Swift changes its storage in place only while nothing else references it).
`CFArrayGetCount`, `CFArrayGetValueAtIndex`, `CFDictionaryGetCount` and the
`CFDictionaryGetValue` family ask the object itself instead (`-count`,
`-objectAtIndex:`, `-objectForKey:`), as CoreFoundation does for an
Objective-C collection, so a loop over a large Swift collection stays linear.
The record leaves the registry when the object is released for good or
destructed, or when its address holds another object. A guest class with a
mutation primitive of its own (`-replaceCharactersInRange:withString:`,
`-replaceObjectAtIndex:withObject:`, `-setObject:forKey:`), or a guest subclass
of a mutable class, can't be followed by CoreFoundation and stops explicitly.
Swift's bridged sets have no CoreFoundation counterpart here. A value that
holds something other than property-list objects makes
`CFPropertyListCreateData` answer NULL with an NSCocoaErrorDomain 3851 error.
The subsequent [dependency follow-up](ALCHEMY_PYTHON_FOLLOWUP.md) adds a bounded
`NSProcessInfo`, `NSAutoreleasePool` and checked `NSLog`/`NSLogv` subset.

This is a value bridge, not an implementation of arbitrary Foundation private
classes or layouts. Bare `NSNumber` initialization requires a typed numeric
initializer. Unknown selectors are resolved and forwarded as in objc4
(`+resolveInstanceMethod:`, `-forwardingTargetForSelector:`, then the
`objc_setForwardHandler` handler); a message nothing answers reports an
unsupported-message diagnostic.
No formatting method forwards guest arguments to a Windows formatter.

## Explicit boundaries

`@throw` and `@catch` use the [guest LLVM runtime](../runtime/README.md).
The guest's libc++abi and libunwind handle guest frames. An uncaught
exception, an unavailable ABI library or an unwind across a native provider
frame stops execution. The FX Foundation provider uses this path for
`NSException` too.

The profile does not cover arbitrary Swift layouts, garbage-collected
metadata, preoptimized shared-cache images or arm64e. Unavailable strong
imports fail during linking. Metadata checks run as the loader registers
each image. Dynamic selector lookup and lazy Swift initialization can still
fail later.

`doctor --deps --json` includes partial provider profiles and Objective-C
section names. The [static inspector](../src/alchemy/inspection.cpp)
conservatively flags `__objc_catlist2` even though the runtime decoder
handles this section. Confirm the result by loading the image.
`objc_metadata_verified` and `execution_verified`
remain false: static symbol resolution does not validate every relocated
metadata pointer or predict selectors requested at runtime.

## Build and acceptance workloads

Use the normal build and test commands:

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --parallel 4 --output-on-failure
build\Release\alchemy.exe --jit-stats build\macos\objc_runtime
build\Release\alchemy.exe --jit-stats build\macos\cf_workload
```

Clang and Mach-O LLD build the permanent fixtures from project-owned C,
Objective-C and declarations using generic ARMv8-A. LLVM's compiler resource
headers supply standard scalar declarations; there is no Apple SDK search.
`link_objc`, `link_foundation`, and `link_core_foundation` are link-only inputs.
Their placeholder bodies never supply runtime behavior.

Acceptance covers dispatch, cross-dylib inheritance, categories, floating-point
and homogeneous/indirect structure results, stack arguments, strong ARC ivar
destruction, plugin registration while workers exist, per-thread pools, Unicode,
CF collections and the Foundation bridge. Each successful guest workload runs
in interpreter and JIT modes at the preferred base and at `0x120000000`, checks
exact output/exit/stderr, and requires nonzero native JIT instruction counts.
Separate units check malformed metadata, protected-selector rollback, shared
ownership, concurrent initialization, recursive dictionary keys, concurrent
mutation, and numeric conversion boundaries. The
[protocol fixture](../tests/fixtures/macos/objc_unsupported.m) checks
protocol lookup, inheritance and adoption before deliberately throwing
without a guest exception runtime. The separate
`alchemy_gui_foundation_exceptions_fixture` tests catching exceptions
with the guest LLVM libraries present.

## Historical verification

On October 1, 2026, all 31 Alchemy CTest groups passed on the final Release
build, including the 15 object-profile groups, the original external sample,
and the existing guest LLVM C++ workloads. The new acceptance programs passed
in all four execution modes. Captured direct JIT runs produced:

| Workload | Exact stdout line | Native guest instructions |
| --- | --- | ---: |
| Cross-dylib Objective-C ABI/ARC | `Objective-C runtime: 27 42` | 771 |
| CF/Objective-C bridge | `CoreFoundation Objective-C bridge: 27` | 1,093 |
| C CoreFoundation workload | `CoreFoundation objects: 27 4 6` | 383 |
| External sample | `Hello World from MacOS: 27` | 22 |

Each line includes a final newline and each program returns zero. The supplied
sample's SHA-256 remained
`63097a1ee99e51840230c98692bade514ed5bbdfe4ef5005f0b4a4f9ad8d6602`.
At the time, the four LLVM runtime binary hashes and six notice hashes
matched their saved provenance.

An earlier complete snapshot passed all 35 groups. After subsequent concurrent
Transmute updates, the final complete run passed 34 of 35. Windows shard 2 failed
`test_guest_opengl_builtin_window` with "native helper pointers escaped into a
guest message". The failure reproduced in the standalone engine test
executable, which does not link Alchemy.
The reproduction and ownership are recorded in
[engine requirements](ALCHEMY_ENGINE_REQUIREMENTS.md#regression-gate-during-object-profile-integration).
The later dependency follow-up passed all four Windows shards on its tested
snapshot. Its full result was 43/46 groups, with only the separately documented
Python RCpc gates failing; the earlier OpenGL regression did not reproduce.

## Provenance

Authored code, assembly, declarations and fixtures retain the project's MIT
license. Existing LLVM runtime notices and provenance remain separate. External
Apple application binaries and the supplied sample remain local audit/test
inputs. This work claims independent implementation, without a formal
clean-room or blanket legal claim.

Interface references include [Apple's ARM64 ABI](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms),
the [CoreFoundation ownership policy](https://developer.apple.com/library/archive/documentation/CoreFoundation/Conceptual/CFMemoryMgmt/Concepts/Ownership.html),
and [Objective-C object initialization](https://developer.apple.com/library/archive/documentation/General/Conceptual/CocoaEncyclopedia/Initialization/Initialization.html).
The target compiler's emitted metadata and authored fixtures verify the
selected layouts and calling conventions.
