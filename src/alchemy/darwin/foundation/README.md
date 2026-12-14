# Foundation

- **Covers:** the Foundation bridge and its extra classes, headless in
  alchemy.exe and alchemy-fx (foundation_bridge.cpp, foundation_extra.cpp).
  Both builds support linking AppleScriptObjC and calling its `NSBundle`
  category on script-free bundles. Discovery checks the selected resource
  directories and their `Scripts` subdirectories. A `.scpt`, `.scptd` or
  `.applescript` resource produces an explicit error. There is no AppleScript interpreter.
  In alchemy-fx only: value classes, collections, strings, scanners,
  predicates, regular expressions, decimal numbers, calendars, formatters,
  JSON, property lists, keyed archives and coding, XML, KVC, KVO (kvo.cpp,
  the one implementation), notification queues, block notification
  observers and distributed notifications, undo, invocations, exceptions,
  bundles, file manager additions and Cocoa scripting;
  NSUbiquitousKeyValueStore as a local per-application store (no iCloud:
  nothing is shared and no external change is ever posted) and
  NSItemProvider within this process (kvs_and_item_providers.cpp).
  NSProxy (proxy.cpp): a root class with a root metaclass; allocation and
  memory management are NSObject's, and every other message reaches a
  subclass's -methodSignatureForSelector: / -forwardInvocation:, which
  NSProxy's own versions refuse (NSInvalidArgumentException).
  NSMetadataQuery with no Spotlight index (a started query gathers nothing)
  and NSHost through libSystem's resolver (metadata_and_hosts.cpp);
  NSUnit, NSUnitConverter, NSUnitConverterLinear, NSDimension, NSMeasurement
  and the 22 standard NSDimension subclasses (units.cpp);
  NSProtocolFromString / NSStringFromProtocol (foundation_bridge.cpp).
- **Associated objects.** [`objc_assoc.cpp`](objc_assoc.cpp) keeps
  Objective-C associations in a per-process table.
- **XPC.** The [launchd provider](../launchd/README.md#nsxpcconnection-alchemy-fx)
  implements NSXPCConnection, NSXPCInterface and NSXPCListener in FX.
- **Headless shells** (headless_shells.hpp): Foundation's own answers for
  names a GUI provider owns in alchemy-fx (NSRunLoop, block notification
  observers). Each `<name>_headless.cpp` is in alchemy.exe
  only, and its `<name>_fx.cpp` twin is empty.
- **Extension points:** NSURL's string constructors consult
  CoreFoundation's `extend_url_strings` handlers (network URLs) before
  Foundation's own file-URL parsing (../corefoundation/README.md).
- **Host dependencies:** files and time through the guest's libSystem;
  Unicode and locale data (normalization, character classes, the system
  time zone, Mac OS Roman text) through the host `locale` area.
- **Exceptions.** In FX, [`-raise` and `+raise:format:`](exceptions.cpp)
  use the Objective-C exception path. Catching them requires guest
  libc++abi and libunwind. Unwinding through native provider frames is
  unsupported. Distributed notifications stay within the process.
- **Registration.** The bridge is installed at startup. The
  [GUI installer](../../gui/install.cpp) registers additional services.
- **Tests.** See the [headless tests](../../../../tests/alchemy_foundation_services_tests.cpp)
  and the [FX test targets](../../../../cmake/darwin/foundation.cmake),
  including `alchemy_gui_foundation_exceptions_fixture` with the LLVM runtime.

## Moved from darwin/identities/

* `file_attribute_keys.cpp`: NSFileModificationDate (its own row; ctest `alchemy_gui_foundation_file_attribute_keys`).
* `threads_and_localizations.cpp`: NSThread main-thread queries, NSBundle localizations, NSFileTypeForHFSTypeCode and class shells (the support kit).
* `class_shells_and_events.cpp`, `geometry.cpp`: headless, every build: the NSUserDefaults class, class shells, NSAppleEventManager (handlers recorded, no events) and NSGeometry.
