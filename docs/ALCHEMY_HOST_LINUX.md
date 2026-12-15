# A Linux host for Alchemy

This page documents Alchemy's Linux host backend (`ALCHEMY_HOST=linux`), how
each host area and fx seam maps to Linux, and what runs in CI.
For a reproducible build and both test lists, see the
[Linux build instructions](ALCHEMY_BUILD.md#linux-x64).

## Linux port snapshot (2026-12-05)

* **Local build.** The Ubuntu 26.04 x86-64 run used Clang 21 and LLD on
  `PATH`. The hosted CI build uses Ubuntu 24.04 and explicit LLVM paths.

  ```sh
  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_LINKER_TYPE=LLD \
    -DTRANSMUTE_WITH_FX=ON -DALCHEMY_HOST=linux
  cmake --build build-linux --target alchemy alchemy-fx alchemy_host_tests fx_host_tests
  ```

  `ALCHEMY_HOST=null` builds too. The Mach-O fixtures build with the
  distribution's clang and `ld64.lld`.
* **fx** has a Linux host backend (`src/fx/host/linux/`). It covers the
  following, and `fx_host_tests` passes (26/26):
  * faults through `sigaction` on an alternate signal stack;
  * guarded access through per-thread `sigsetjmp` recovery points;
  * an address-space table behind `vm::query` (using Linux 6.11+ `PROCMAP_QUERY`
    with `/proc/self/maps` fallback), with placeholders as `PROT_NONE`
    reservations and memfd views;
  * DWARF CFI (`.eh_frame` CIE/FDEs translated from the code arena's Win64
    unwind metadata and registered via `libgcc_s`'s `__register_frame`), so
    C++ exceptions unwind cleanly across translated frames;
  * futex locks;
  * pthreads.
* **The PE guest personality** (`fx/loader`, `fx/abi`) is Windows-only. On
  Linux:
  * `src/fx/runtime/pe_absent.cpp` keeps the external (Mach-O) module
    registry;
  * `fx/seh` builds with its own copies of the ARM64 exception layouts
    (`fx/seh/arm64_nt.hpp`).
* **Calling convention.** Generated code keeps the Win64 convention on every
  host. `FX_GENERATED_ABI` (`transmute/fx/context.hpp`) marks the C++ side of
  each crossing as `ms_abi` on System V hosts: helpers, host callbacks and
  leaves, the enter and abort stubs. `host_call_bridge` takes the System V
  convention on Linux, because system libraries call it.
* **Alchemy** has a Linux host backend (`src/alchemy/host/linux/`). These areas
  include files, process (fork + execve spawns, pidfds), sync (eventfds,
  robust pthread mutexes, named semaphores over FIFOs), time, vm, sections (memfd, POSIX
  shared memory), net (BSD sockets), ipc (abstract UNIX sockets), system
  (power requests and sleep/wake notifications through logind), debug, locale and icu (the distribution's
  ICU), crypto and http (OpenSSL 3, libcurl, GSettings `org.gnome.system.proxy`
  and built-in PAC `auto_proxy` evaluation; data protection below), and
  `dns_sd` (address lookups plus Avahi DNS-SD `available`, `browse`,
  `browse_domains`, `resolve` and `register_service` via runtime
  `dlopen("libavahi-client.so.3")`). The debug area's fatal-fault handler passes each
  fault to the fx engine's
  handler first (a guarded read or a guest fault is the engine's), in either
  installation order.
* **Guest paths.** As on Windows, libSystem maps the Alchemy root's
  directories (`/Applications`, `/Library`, `/Users`, `/etc`, `/usr`, ...)
  and the fonts view (`/System/Library/Fonts`) to their host locations.
  The read-only `/System`, `/System/Library` and `/System/Library/Frameworks`
  directories exist in guest space even on a host without a `/System`
  directory. Outside those mappings, absolute guest paths use Linux paths.
* **Data protection** (`crypto::protect` / `unprotect`, DPAPI on Windows)
  seals data with AES-256-GCM under a 32-byte per-user key kept in the
  desktop's secret store (the Secret Service: GNOME Keyring, KWallet).
  libsecret is loaded at run time.
  * It never prompts. The key is read and stored only in the existing,
    unlocked collection that the "default" alias names. That is checked
    first, without creating or unlocking anything.
  * Without libsecret, a Secret Service, a default collection, or with that
    collection locked, both calls return `Error::unsupported` (which
    Security.framework's keychain surfaces as `errSecNotAvailable`). There is no
    fallback to a key file.
  * One race is left: a collection locked between the check and the key
    lookup can still make libsecret ask to unlock it.
  * Tests that reach a keyring run inside `dbus-run-session` with their own
    unlocked `gnome-keyring-daemon`. DISPLAY and WAYLAND_DISPLAY are unset,
    and HOME and XDG_RUNTIME_DIR are private, so no prompt can reach a
    desktop. GLib falls back to `$XDG_RUNTIME_DIR/bus`, so unsetting
    DBUS_SESSION_BUS_ADDRESS alone is not enough.
* **The window server** (`src/alchemy/host/linux/gui/window_server.cpp`,
  `wayland_window_server.cpp`) supports both native Wayland and X11/XCB,
  selecting Wayland automatically when `WAYLAND_DISPLAY` connects cleanly
  with seamless fallback to X11/Xvfb (override via
  `ALCHEMY_LINUX_BACKEND=wayland|x11`):
  * **Native Wayland** (`gui/wayland_window_server.cpp`, runtime
    `dlopen("libwayland-client.so.0")` and `libwayland-cursor.so.0`, zero
    extra link dependencies): `xdg_wm_base` / `xdg_toplevel` /
    `zxdg_decoration_manager_v1` SSD, double-buffered `memfd` `wl_shm`
    `present_bitmap`, HiDPI `wl_output.scale` + `wp_fractional_scale_v1` +
    `wp_viewporter`, `wl_keyboard` + `xkbcommon-compose`, `wl_pointer` +
    cursor themes/custom images + `zwp_pointer_constraints_v1` +
    `zwp_relative_pointer_v1`, `wl_data_device` clipboard & DnD, Wayland
    display fd polling in `gui/run_loop.cpp`, and `VK_KHR_wayland_surface`
    in `gui/gpu.cpp`. Tested headless in `alchemy_gui_host` against an
    in-process `libwayland-server.so.0` mock compositor.
  * **X11/XCB** (`gui/window_server.cpp`, with xkbcommon for keys; packages
    listed in `cmake/AlchemyHost.cmake`):
    * top-level windows, expose, move, resize, focus and close notifications;
    * mouse buttons, click counts, the wheel and motion;
    * keys with macOS key codes and NSEvent function-key characters;
    * `present_bitmap` through PutImage;
    * a run-loop wait that polls the X socket with the handles;
    * screens: RandR 1.5 monitors, the primary one at AppKit's origin, the
      window manager's work area as the visible frame;
    * the X CLIPBOARD selection for UTF-8 text and PNG images, both ways
      (INCR transfers too; XFixes counts other clients' changes);
    * cursors from the cursor theme (the core cursor font's names as
      fallbacks), Render ARGB cursors from images, XFixes hiding;
    * HiDPI backing scale (`GDK_SCALE`, `QT_SCALE_FACTOR`, `Xft.dpi` from
      `RESOURCE_MANAGER`), live `backing_changed` notifications;
    * drag and drop (XDND v5, `text/uri-list` and UTF-8 text payloads);
    * IME / XKB Compose dead keys (`xkbcommon-compose`);
    * cursor confinement (`xcb_grab_pointer`) and relative mouse mode
      (XInput2 `XI_RawMotion` via `dlopen("libxcb-xinput.so.0")` with
      pointer-warp fallback).
* **The ui area** (`gui/ui.cpp`): idle time (X ScreenSaver), the keyboard
  kind (the XKB layout), appearance, accessibility and desktop picture get/set
  from GSettings/GTK, the pixel under the pointer, a timerfd frame timer,
  `xdg-open` / `FileManager1` for opening and revealing, Hunspell spell
  checking (loaded at run time, with the dictionaries in `/usr/share/hunspell`),
  open/save file panels (`org.freedesktop.portal.FileChooser` over `sd-bus`
  with runtime `libgtk-3.so.0` fallback), and native alerts (`GtkMessageDialog`
  via runtime `libgtk-3.so.0`; non-blocking `Error::unsupported` when cloaked
  or headless).
* **Vulkan and OpenGL** (`gui/gpu.cpp`, `gui/gl.cpp`):
  * Vulkan: the system loader (`libvulkan.so.1`) with `VK_KHR_wayland_surface`
    on Wayland sessions and `VK_KHR_xcb_surface` on X11 sessions. On WSL the
    device is Mesa's lavapipe (`apt install libvulkan1 mesa-vulkan-drivers`).
    The MSL compiler runs the distribution's clang as on Windows.
  * OpenGL (`CGL`): runtime `dlopen("libEGL.so.1")` preferring
    `EGL_PLATFORM_SURFACELESS_MESA` (works headless without `DISPLAY` as well
    as under X11), supporting both Core Profile (4.6 down to 3.2) and
    Compatibility Profile contexts, context sharing, and pbuffer drawables;
    `alchemy_gui_opengl` passes headless on Mesa llvmpipe (Core 4.5 +
    Compatibility 4.5).
* **Media** (`gui/audio.cpp`, `midi.cpp`, `camera.cpp`, `speech.cpp`,
  `media_codec.cpp`). `apt install libpulse-dev libasound2-dev`, and for
  codecs `libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev`.
  * audio: PulseAudio's client library (PipeWire and WSLg serve it),
    including playback, capture and monitor-source loopback capture
    (`open_loopback`);
  * MIDI: ALSA's sequencer (none in WSL);
  * cameras: V4L2, NV12 and YUYV (none in WSL);
  * speech: unsupported (speech-dispatcher only speaks aloud; eSpeak NG is
    GPL);
  * codecs: GStreamer and the plug-ins the system already has, opened at
    run time (dlopen); nothing is bundled. Built without its headers, or
    run without GStreamer, the codecs answer `Error::unsupported`; a codec
    without a plug-in is listed empty. On Ubuntu 26.04 with the
    distribution's plug-in sets: x264enc, openh264enc and x265enc;
    voaacenc and avenc_aac; avdec_h264, avdec_h265 and avdec_aac.
* **2D drawing** (`gui/canvas.cpp`). Surfaces are Cairo image surfaces of
  premultiplied BGRA. They cover:
  * paths, clips, the three blends and the brushes (solid, tiles, linear
    gradients);
  * bitmaps, at the three interpolations;
  * glyphs, drawn through cairo-ft with vertical-only hinting, as
    DirectWrite's natural mode draws them.

  `Geometry::widened` is its own polygon stroker (Cairo has no public
  widening): flattening to 0.05, dashes, joins and caps. Its result fills
  with the non-zero rule. Compared with Direct2D on a fixed scene
  (`ALCHEMY_HOST_TEST_CANVAS_REPORT=<file>`, with
  `ALCHEMY_HOST_TEST_FONT_FILE` for glyphs), pixels differ by 0.6 per
  channel on average. The differences are antialiased edges, aliased
  diagonals and glyph coverage.
* **System text rasterizing** (`gui/raster_text.cpp`), GDI's counterpart.
  fontconfig picks the face, which FreeType hints. Ascent, descent and
  advances come from the face's VDMX and hdmx tables where it has them, as
  GDI reads them. With arial.ttf registered, the metrics and advances equal
  GDI's at 12, 16 and 64 px, with two exceptions:
  * cap and x heights are the face's real ones; win32 reports em/2 and
    em/4, because GDI documents those fields as unsupported;
  * one advance at 64 px differs.
* **Image files** (`gui/images.cpp`). PNG uses libpng, JPEG uses TurboJPEG,
  TIFF uses libtiff with pages as frames, and GIF uses giflib with frames as
  stored. BMP and ICO are read here. Frame facts follow WIC's, including
  96 dpi when a file names none.
  * Checked (`ALCHEMY_HOST_TEST_IMAGE_REPORT`, `ALCHEMY_HOST_TEST_IMAGE_OUT`):
    JPEG pixels are identical to WIC's. Each host reads the other's PNG,
    TIFF, BMP, JPEG and GIF output.
  * Where WIC differs:
    * it makes a GIF's transparent index opaque (in its palette colour);
      Linux keeps it clear;
    * it reports 10 bits for its own BMP;
    * it orders ICO frames differently.
* **Fonts and text layout** (`gui/fonts.cpp`, `gui/text_layout.cpp`).
  `apt install libpango1.0-dev` (it brings FreeType, fontconfig, HarfBuzz
  and FriBidi), plus `fonts-liberation` for metric-compatible Arial, Times
  New Roman and Courier New, and `fonts-open-sans` as Segoe UI's nearest
  packaged stand-in. They work as follows:
  * The system fonts are fontconfig's system font set.
  * `register_font_file` adds a file to its application font set. The bytes
    go into a memfd, kept open and added by its `/proc/self/fd` path.
  * Faces are FreeType faces. Names come from fontconfig. Weight, width and
    slope come from OS/2, and vertical metrics follow Windows (usWin*, or
    the OS/2 typographic values under USE_TYPO_METRICS).
  * Families match in the CSS order (stretch, style, weight).
  * The Windows families the macOS layer maps Apple names to (Segoe UI,
    Arial, Consolas, Times New Roman, ...; `coretext/fonts.cpp`) get
    fontconfig's stand-in when the system lacks them. The family's own
    aliases come first (Arial gives Liberation Sans), then nearer families
    where installed, then its generic family in its language. Other unknown
    families stay not found.
    * Segoe UI tries Selawik (metric-compatible) and then Open Sans.
    * System text rasterizing (`gui/raster_text.cpp`), which AppKit's
      software text uses with these family names, takes the same stand-ins.
    * Measured with HarfBuzz against Windows's segoeui.ttf on mixed text:
      Open Sans is 4.5% wider and DejaVu Sans 13% wider.
  * Fallback is fontconfig's sorted list for the family.
  * `layout_text` is a Pango layout over the same fontconfig configuration:
    HarfBuzz shaping, FriBidi, fontconfig fallback, word and character
    wrapping without inserted hyphens, justification and tabs. Each span's
    tag travels as a foreground colour.

  Checked against DirectWrite on the same `arial.ttf`
  (`ALCHEMY_HOST_TEST_FONT_REPORT=<file> alchemy_gui_host` prints both
  hosts' readings). Names, metrics, glyph metrics, glyphs, tables, kerned
  advances and line breaks are equal. Outlines agree to 0.003 px.
  Remaining differences:
  * run baselines: DirectWrite adds the line gap above each line (CoreText
    reads only x);
  * letter spacing: Pango puts half before each character;
  * a tab that ends a wrapped line is a zero-width space glyph rather than
    no glyph.

  `alchemy_gui_host` checks fonts with DejaVu Sans on Linux and Arial on
  Windows. `ALCHEMY_HOST_TEST_SKIP_AREAS` can omit specific host-test areas
  when an environment lacks a host service (Linux CI sets `power` because
  logind's `Inhibit` requires desktop polkit rights).
* **What runs** (cloaked, `ALCHEMY_NETWORK=loopback`):
  * the console Mach-O fixtures (hello, dylib_app, weak_import, syscalls);
  * Blender's CPython 3.11 (`--version`, `-c` with json/hashlib/re/os,
    `site`, exit codes);
  * LLVM 23's `clang --version`, `ld64.lld --version` and `clang -c`, with
    the LLVM and libxml2 runtimes from `--runtime-dir`;
  * on a private display (`Xvfb :99`, `DISPLAY=:99`, not the desktop):
    `gui_link_smoke`, `gui_window_events`, `gui_text_input`, and Metal's
    `gui_metal_compute` and `gui_metal_triangle` on lavapipe. Driven with
    real X input through `xdotool`, `gui_window_events` reports clicks,
    double clicks, the wheel, shifted keys, arrows, function keys and
    modifier changes;
  * QLab 5.6.3 draws its welcome window (fontconfig stand-ins for the
    Windows families CoreText names);
  * Swift ARM64 guest suite (9/10 fixtures pass under `alchemy-fx`);
  * Blender 4.5.14 LTS headless Cycles CPU render (`-b`, 320x240 8 spp) and
    Blender 4.5.14 LTS GUI on Xvfb + Mesa lavapipe + `libm2v_capi.so` (full
    3D viewport, splash screen, outliner, properties and timeline; set
    `ALCHEMY_METAL_DEVICE_NAME` when running on lavapipe without
    `VK_KHR_fragment_shader_barycentric`);
  * Google Chrome 155 multi-process GUI on Xvfb with V8 JIT: software
    compositor (`--disable-gpu`), bundled SwiftShader WebGL 2, and default
    Skia Graphite / Dawn Metal + ANGLE Metal on Mesa lavapipe with
    `libm2v_capi.so` (`scripts/m2v/build_capi.sh`), passing the full
    GPU/WebGL/WebGPU/Wasm/JIT/AV1 matrix under `scripts/chrome/pages/`
    (`webgl`, `webgpu`, `webgl_scene`, `webgpu_scene`, `gpu_breadth`,
    `gpu_formats`, `gpu_interop`, `gpu_shaders`, `wasm`, `jit_churn`,
    `av1_webcodecs`);
  * Visual Studio Code 1.142 as Node (`--version` with `ELECTRON_RUN_AS_NODE=1`)
    and multi-process GUI on Xvfb with V8 JIT, passing the full probe
    (`scripts/vscode/probe-extension/`: TypeScript editor, ripgrep file/text
    search, Search view, integrated `node-pty` terminal, clean `Browser.close`
    exit);
  * Mach ports, file ports and IOSurfaces between processes
    (`alchemy_fx_mach_cross`, the IOSurface cross-process tests).
* **Descriptors for other processes** (`fd_broker.cpp`). Linux has no
  DuplicateHandle: a descriptor reaches another process only over a UNIX
  socket (`SCM_RIGHTS`), with the receiver taking part. Every process of the
  backend runs a descriptor broker thread on the abstract socket
  `alchemy-fd-broker.<uid>.<pid>`, which takes a descriptor and answers with
  its number there. A child started suspended takes them over its spawn gate
  (a socket pair) and keeps them across `execve`.
  `process::duplicate_into`, `sections::duplicate_into` and
  `net::export_socket` go through it. Only the same user's processes are
  served.
* **Guest child status** (`process.cpp`). The direct parent keeps the
  receive side of the suspended launch socket. An Alchemy child sends its
  full exit code there when it exceeds 255. After `waitid` confirms a
  normal exit, the parent accepts a complete record with a matching low
  byte. Repeated queries can peek at the same result. Ordinary host programs
  retain the host wait status. Dropping a launch gate without resuming it
  closes the outgoing half, allowing the child to proceed.
* **Case-insensitive Alchemy root lookups** (`src/alchemy/path_case.cpp`).
  macOS apps expect APFS-style case-insensitive, case-preserving lookups inside
  the Alchemy root (`/Applications`, `/Library`, `/Users`, `/etc`, `/opt`,
  `/private`, `/usr`, `/var`), while Linux filesystems (and WSL kernels without
  ext4 casefold) are case-sensitive. Paths inside the configured Alchemy root
  pass through `resolve_alchemy_root_case`: exact hits stay a single `lstat`,
  misses consult a bounded mtime-validated directory cache (ASCII fast path +
  `host::locale::map` for non-ASCII UTF-8), new leaves preserve requested
  casing, and renames handle case-only and case-colliding targets cleanly.
  Paths outside the root remain native case-sensitive.
* **Not done yet:**
  * `NSSpeechSynthesizer` (no permissive offline Linux TTS library);
  * the x64 reference JIT and the PE personality (Windows-only by design).
* **Guest runs on WSL.** WSL sessions inherit WSLg's `DISPLAY=:0` (the
  desktop): set `DISPLAY` to a private `Xvfb` display or unset it. Don't set
  `HOME` to a guest path either: the host reads it too.
* **Recorded CI results.** This snapshot used 209 headless tests and 8
  display-backed tests. The six conformance suites had 2,606 cases. The
  recorded Linux run passed 1,104/1,104 baseline passes plus 118 newly
  passing tests and `dispatch/context_for_key`, for 1,223 passes and zero regressions.

## Linux CI coverage

The [Linux job](../.github/workflows/ci.yml) builds the Linux and null
backends separately. The Linux backend runs the [headless list](../scripts/ci/linux_tests.txt)
and the [display-backed list](../scripts/ci/linux_xvfb_tests.txt) under Xvfb
for tests that need a display. The latter includes `alchemy_gui_host`'s
Wayland mock compositor and PulseAudio loopback. The headless list includes
the Foundation service tests with the reference interpreter and the standalone
SDK check, which runs thirteen ARM64 macOS programs through `alchemy-fx`.
Two exercise both worker and process fork modes. The fork environment
program also checks automatic selection and refusal of unsupported state.
The Windows job also runs the reference JIT checks and staged SDK tests.
The `conformance-linux` job
uses the [conformance harness](../scripts/conformance/README.md#in-ci).
Pushes and pull requests select its quick mode.

The macOS layer (`src/alchemy/darwin/`, the loader, the Objective-C
runtime) talks to the operating system only through the host API in
`include/alchemy/host/` (see [ALCHEMY_PROVIDERS.md](ALCHEMY_PROVIDERS.md)).
Windows is `src/alchemy/host/win32/`, Linux is `src/alchemy/host/linux/`, and
fx has its own host seams under `src/fx/host/`. Nothing in `src/alchemy/darwin/`
branches on the host OS.

* **Boundary verification (`ALCHEMY_HOST=null`).** The null backend reports
  unsupported host operations. [AlchemyHost.cmake](../cmake/AlchemyHost.cmake)
  puts poison headers first on the macOS layer's include path so a direct
  include of a listed OS header fails the build. CI builds `alchemy` and
  `alchemy_host_tests` and runs `alchemy_host` for this backend.

## Host API areas

| Area | Windows backend | Linux backend (`src/alchemy/host/linux/`) |
| --- | --- | --- |
| `vm` | VirtualQuery, VirtualLock, GetSystemInfo | `PROCMAP_QUERY` (Linux 6.11+) with `/proc/self/maps` fallback, `mlock`/`munlock`, `sysconf(_SC_PAGESIZE)`. |
| `sections` | CreateFileMapping, MapViewOfFile, DuplicateHandle across processes | Anonymous sections use `memfd_create`. Named sections use `shm_open` and shared `flock` locks. Last close releases the name, and a later lookup reclaims names left by terminated processes. The descriptor broker exports handles with `SCM_RIGHTS`. |
| `files` | CreateFileW, Get/SetFileInformationByHandle, LockFileEx, MoveFileExW, reparse points, NTFS streams for xattrs, SDDL for modes | `openat`, `pread`/`pwrite`, `statx`, `renameat2`, `linkat`/`symlinkat`, `getdents64`, `fcntl` record locks, `getxattr` (`user.` namespace), native modes/owners, `inotify` tree watch. |
| `net` | WinSock (incl. AF_UNIX), WSAPoll, GetAdaptersAddresses | BSD sockets (AF_UNIX native), `poll`, `getaddrinfo`, `getifaddrs`; cross-process export via `fd_broker.cpp`. |
| `dns_sd` | windns DNS-SD client (`DnsServiceBrowse`/`Resolve`/`Register`), `GetAddrInfoW` | `getaddrinfo` plus Avahi DNS-SD (`available`, `browse`, `browse_domains`, `resolve`, `register_service`) via runtime `dlopen("libavahi-client.so.3")`. |
| `http` | WinHTTP (NSURLSession, CFNetwork, PAC) | `libcurl` over OpenSSL 3; proxy settings from environment and GSettings (`org.gnome.system.proxy`) plus built-in PAC `auto_proxy` evaluation. |
| `process` | CreateProcessW + handle lists, job objects, Toolhelp, LoadLibrary | `fork` + `execve` with spawn gate, `pidfd_open`, `/proc` inspection, `dlopen`/`dlsym`. |
| `ipc` | Named pipes (Mach transport), DuplicateHandle, WSADuplicateSocket | Abstract UNIX domain sockets with `SCM_RIGHTS` descriptor passing (`fd_broker.cpp`). |
| `sync` | Events, named semaphores, WaitForMultipleObjects, thread-pool timers | `eventfd`, `timerfd`, `poll`, robust pthread mutexes with shared mappings for named locks, and FIFOs for named semaphores. |
| `time` | QueryUnbiasedInterruptTimePrecise, GetSystemTimePreciseAsFileTime | `clock_gettime(CLOCK_MONOTONIC)` / `CLOCK_REALTIME`, `clock_nanosleep`. |
| `locale` / `icu` | NLS (`LCMapStringEx`, `CompareStringEx`, `NormalizeString`), Windows `icu.dll` | Distribution `libicu` for collation, normalization, case mapping, encodings and time zones; `/etc/localtime` and `TZ`. |
| `crypto` | BCrypt, NCrypt, Cert*, DPAPI, SChannel | `getrandom`, OpenSSL 3 (`libcrypto`/`libssl`) for digests, ciphers, keys, X.509 and TLS; `protect`/`unprotect` via AES-256-GCM with per-user key in Secret Service (`libsecret`, dlopen'd, never prompts). |
| `system` | GlobalMemoryStatusEx, power APIs, registry, adapters | `/proc/meminfo`, `/proc/stat`, `sysinfo`, `/sys/class/power_supply`, logind D-Bus power inhibitors and `watch_sleep`, `uname`, `gethostname`. |
| `ui` | Win32 windows, messages, DPI, clipboard, OLE drag and drop, IMM, DWM cloak, TaskDialog, shell | Native Wayland (`wayland_window_server.cpp`, runtime-loaded `libwayland-client.so.0` + `libwayland-cursor.so.0`: xdg-shell, SSD, `wl_shm`, fractional scale/viewporter, XKB Compose, pointer constraints/relative motion, `wl_data_device`) with automatic X11/XCB fallback (`window_server.cpp`), GSettings/GTK appearance & alerts, `xdg-desktop-portal` file dialogs, Hunspell, `xdg-open`/`FileManager1`. |
| `audio` | WASAPI device enumeration, output, capture and process loopback streams, microphone consent store | PulseAudio client library (served by PipeWire and WSLg): playback, capture and monitor-source loopback capture (`open_loopback`). |
| `midi` | WinMM `midiIn*`/`midiOut*` | ALSA sequencer. |
| `speech` | SAPI 5 `ISpVoice` speaking into a memory stream | Unsupported (`Error::unsupported`; speech-dispatcher only speaks aloud, eSpeak NG is GPL). |
| `camera` | Media Foundation source readers (`MFEnumDeviceSources`, NV12 output) and webcam consent store | V4L2 (NV12 and YUYV). |
| `media_codec` | Media Foundation encoder/decoder transforms (`MFTEnumEx`) | GStreamer (`dlopen` at run time) using whatever plug-ins the host system has installed. |
| `gpu` / `gl` | Vulkan loader + `VK_KHR_win32_surface`; Direct2D, DirectWrite, GDI raster text, WIC; WGL | Vulkan loader (`libvulkan.so.1`) + `VK_KHR_wayland_surface` / `VK_KHR_xcb_surface`; Cairo, Pango, FreeType, fontconfig, HarfBuzz, libpng, TurboJPEG, libtiff, giflib; runtime-loaded `libEGL.so.1` (surfaceless Mesa + X11, Core & Compatibility profiles). |
| `debug` | SetUnhandledExceptionFilter, SetErrorMode, RtlVirtualUnwind, RtlCaptureStackBackTrace | `sigaction` on alternate stack (cooperates with fx's fault handler), `backtrace()`, `dladdr`. |
| network policy (`ALCHEMY_NETWORK`) | in `src/alchemy/host/common/`, above the backends | unchanged: every backend inherits it. |

## fx engine host seams

The engine has its own seams under `src/fx/host/` (`win32` and `linux`). Their
exact list and state are in [FX_HOST_SEAMS.md](FX_HOST_SEAMS.md).

| Seam | Windows (`src/fx/host/win32/`) | Linux (`src/fx/host/linux/`) |
| --- | --- | --- |
| Faults (guest memory faults, JIT traps) | vectored exception handler (VEH) | `sigaction(SIGSEGV/SIGBUS/SIGILL/SIGTRAP)` with `SA_SIGINFO` on an alternate signal stack; `ucontext_t` |
| Calling convention of generated host code | Win64 (`rcx/rdx/r8/r9`, shadow space, callee-saved `xmm6-15`) | Keeps Win64 in generated code; C++ helpers/callbacks/stubs carry `FX_GENERATED_ABI` (`ms_abi`) on System V hosts |
| Guest memory placeholders and views (VA = guest VA) | `VirtualAlloc2(MEM_RESERVE_PLACEHOLDER)` + `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` | `mmap(PROT_NONE)` reservations, `mmap(MAP_FIXED)` / `memfd` shared and file-backed views, `PROCMAP_QUERY` / `/proc/self/maps` |
| Thread context and TLS | `GetThreadContext`, TEB-based TLS | `pthread_getspecific`/`thread_local`, `ucontext_t` from signal handler |
| Code cache file mapping | file mapping of the code cache | `mmap` of the cache file (`MAP_PRIVATE` / `MAP_SHARED`) |
| Unwind metadata for generated code | `RtlInstallFunctionTableCallback` (Win64 `UNWIND_INFO`) | DWARF CFI (`.eh_frame` translated from Win64 `UNWIND_INFO`, registered via `__register_frame`) |

## What a Linux arm64 host could skip or simplify

On a Linux arm64 host, the guest's arm64 code runs on an arm64 CPU, and
POSIX is closer to Darwin than Win32 is.

* **Translation.** fx translates arm64 to x64. An arm64 host could run
  guest code natively, and keep fx only for the entry, exit and
  system-call trampolines and for the few instructions Linux disallows
  (none in EL0 user code, in practice).
  * The JIT, the code cache and the calling-convention seam would shrink
    to a small trampoline layer.
  * The fault seam would remain, for guest-visible memory faults.
* **Page size.** Darwin arm64 uses 16 KiB pages.
  * A Linux arm64 kernel built with 16 KiB pages (`CONFIG_ARM64_16K_PAGES`,
    as on Asahi) matches Darwin exactly. 4 KiB kernels work as they do on
    x64 today. 64 KiB kernels cannot honour 16 KiB-granular protections.
* **libSystem semantics.** Many of them become thin wrappers: POSIX file
  modes and owners, record locks, AF_UNIX, `fork`-like spawning, signals
  and `mmap`.
  * Most of the emulation in `darwin/libsystem/` is not needed on Linux:
    NTFS streams standing in for xattrs, the symlink records,
    SDDL-derived modes, and named pipes standing in for Mach ports.
* **Mach IPC.** It still needs Alchemy's own implementation; Linux has no
  Mach ports. UNIX sockets with `SCM_RIGHTS` carry it more directly than
  named pipes with handle duplication.
* **Things that stay as large as on Windows:**
  * the UI (Wayland, with X11 as fallback);
  * the 2D, text and imaging stack under CoreGraphics and CoreText;
  * audio and MIDI;
  * TLS and the keychain.
