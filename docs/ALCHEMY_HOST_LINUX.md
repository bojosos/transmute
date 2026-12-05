# A Linux host for Alchemy

This page maps each host area to Linux. The Linux backends are in progress.

## State (2026-12-05)

* **Build.** Clang 21 on Ubuntu 26.04 (x86-64) builds `alchemy`, `alchemy-fx`,
  `alchemy_host_tests` and `fx_host_tests`:

  ```sh
  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_LINKER_TYPE=LLD \
    -DTRANSMUTE_WITH_FX=ON -DALCHEMY_HOST=linux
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
  are written: files, process (fork + execve spawns, pidfds), sync (eventfds;
  named mutexes and semaphores as FIFOs), time, vm, sections (memfd, POSIX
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
  and the fonts view (`/System/Library/Fonts`) to their host locations; any
  other absolute guest path is the host's own.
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
  Windows. `ALCHEMY_HOST_TEST_SKIP_AREAS` (images, fonts, canvas,
  raster_text, midi, audio, platform, media_codecs) leaves out the areas
  that aren't written yet.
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
* **Not done yet:**
  * case-insensitive lookups under the Alchemy root (WSL's kernel has no ext4
    casefold);
  * `NSSpeechSynthesizer` (no permissive offline Linux TTS library);
  * the x64 reference JIT and the PE personality (Windows-only by design).
* **Guest runs on WSL.** WSL sessions inherit WSLg's `DISPLAY=:0` (the
  desktop): set `DISPLAY` to a private `Xvfb` display or unset it. Don't set
  `HOME` to a guest path either: the host reads it too.
* **CI.** `.github/workflows/ci.yml`'s `linux` job builds both backends on
  `ubuntu-24.04` with Clang 21 and runs the headless tests in
  `scripts/ci/linux_tests.txt` (209 tests, including `alchemy_gui_devices` and
  `alchemy_gui_opengl`) and the display-backed GUI tests in
  `scripts/ci/linux_xvfb_tests.txt` (8 tests, including `alchemy_gui_host`'s
  in-process Wayland mock compositor and PulseAudio loopback) on Xvfb. The
  `conformance-linux` job runs all six open-source conformance suites
  (`scripts/conformance/`, 2,606 tests: 1,104/1,104 baseline passes plus 118
  newly passing and `dispatch/context_for_key` = 1,223 total passes, 0
  regressions) under the Linux `alchemy-fx` build.

The macOS layer (`src/alchemy/darwin/`, the loader, the Objective-C
runtime) talks to the operating system only through the host API in
`include/alchemy/host/` (see [ALCHEMY_PROVIDERS.md](ALCHEMY_PROVIDERS.md)).
Windows is `src/alchemy/host/win32/`. A Linux port is
`src/alchemy/host/linux/` plus the fx engine's own host seams, listed
below. Nothing in `src/alchemy/darwin/` changes.

* **Starting.** Copy `src/alchemy/host/null/`: it implements every call as
  a failure. Replace the calls one by one, and add `linux` to the
  `ALCHEMY_HOST` values in `cmake/AlchemyHost.cmake`.
* **Building.** The null backend's Windows build already proves that the
  macOS layer compiles without OS headers. In that build, CMake places
  poison copies of the OS headers first on the macOS layer's include path,
  so any stray OS include fails the build.
  * `alchemy-fx`, `alchemy` and `alchemy_host_tests` build and link against
    `host/null` (`ALCHEMY_HOST=null`) with 56 OS headers poisoned. This was
    first verified at the end of the refactor wave, on 2026-10-18.
  * The null `alchemy-fx` runs: it prints its usage and fails explicitly at
    its first host call.

## Host API areas

| Area | Windows backend today | Linux calls |
| --- | --- | --- |
| `vm` | VirtualQuery, VirtualLock, GetSystemInfo | `/proc/self/maps` (or `mincore`) for queries, `mlock`/`munlock`, `sysconf(_SC_PAGESIZE)`. Page size 4 KiB; on arm64 hosts often 16 or 64 KiB (see "Linux arm64"). |
| `sections` | CreateFileMapping, MapViewOfFile, DuplicateHandle across processes | `memfd_create` + `ftruncate` + `mmap(MAP_SHARED)`. Passing a section to another process is passing its descriptor (`SCM_RIGHTS`). |
| `files` | CreateFileW, Get/SetFileInformationByHandle, LockFileEx, MoveFileExW, reparse points, NTFS streams for xattrs, SDDL for modes | `openat2`/`openat`, `pread`/`pwrite`, `statx`, `renameat2`, `linkat`/`symlinkat`, `getdents64`, `fcntl(F_OFD_SETLK)` (POSIX record locks), `getxattr` family (`user.` namespace), native modes and owners, `inotify`/`fanotify` for change watching. Darwin semantics stay in libsystem; most of them map more directly than on Windows. |
| `net` | WinSock (incl. AF_UNIX), WSAPoll, GetAdaptersAddresses | BSD sockets (AF_UNIX native), `poll`/`epoll`, `getaddrinfo`, `getifaddrs` + netlink for adapters. |
| `dns_sd` | the windns DNS-SD client (DnsServiceBrowse, DnsServiceResolve, DnsServiceRegister), GetAddrInfoW | Avahi over D-Bus (`ServiceBrowser`, `ServiceResolver`, `EntryGroup`, `HostNameResolver`), or a built-in mDNS responder; `getaddrinfo` (nss-mdns) for `.local` names. |
| `http` | WinHTTP (NSURLSession, CFNetwork, PAC) | libcurl, or no host stack at all: NSURLSession implemented over the `net` area and the `crypto` TLS stack. Proxy settings from the environment (`http_proxy`) or GSettings. |
| `process` | CreateProcessW + handle lists, job objects, Toolhelp, LoadLibrary | `posix_spawn`/`clone3` with an explicit descriptor list, `pidfd_open` + `poll` for exit watching, `/proc` for process lists, `dlopen`/`dlsym`. A process tree that dies together: `PR_SET_PDEATHSIG` or a cgroup instead of a job object. |
| `ipc` | Named pipes (Mach transport), DuplicateHandle, WSADuplicateSocket | UNIX domain sockets (`SOCK_SEQPACKET`) with `SCM_RIGHTS` to pass descriptors. Simpler than the Windows transport: rights travel in-band with messages. |
| `sync` | Events, named semaphores, WaitForMultipleObjects, thread-pool timers | `eventfd`, `timerfd`, `epoll` as the multi-wait; futexes for in-process waits; cross-process semaphores in a shared `memfd` (`sem_init(pshared)`). |
| `time` | QueryUnbiasedInterruptTimePrecise, GetSystemTimePreciseAsFileTime | `clock_gettime(CLOCK_MONOTONIC)` (mach_absolute_time excludes sleep, like MONOTONIC), `CLOCK_REALTIME`, `clock_nanosleep`. |
| `locale` | NLS (LCMapStringEx, CompareStringEx, NormalizeString), ICU time zones | ICU (the system `libicu`) for collation, normalization, case mapping and time zones; `/etc/localtime` and `TZ` for the zone. |
| `crypto` | BCrypt, NCrypt, Cert*, DPAPI, SChannel | `getrandom`; OpenSSL (libcrypto/libssl) or a bundled library for digests, ciphers, keys, X.509 and TLS; data protection with a per-user key in the Secret Service (libsecret), never a local key file. |
| `system` | GlobalMemoryStatusEx, power APIs, registry, adapters | `/proc/meminfo`, `sysinfo`, PSI (`/proc/pressure/memory`) for memory pressure, `/sys/class/power_supply` for battery, UPower or logind (D-Bus) for sleep/wake and power assertions (inhibitors), `uname`, `gethostname`. |
| `ui` | Win32 windows, messages, DPI, clipboard, OLE drag and drop, IMM, DWM cloak, TaskDialog, shell | Wayland (xdg-shell, xdg-decoration, fractional-scale, text-input-v3, data-device for clipboard and drag and drop, xdg-desktop-portal for file dialogs) with X11 (XCB) as a fallback; "cloaked" runs as an off-screen or headless compositor (e.g. `weston --backend=headless`). |
| `audio` | WASAPI device enumeration, output and capture streams, the microphone consent store | PulseAudio's client library for devices and streams (PipeWire and WSLg serve it). |
| `midi` | WinMM `midiIn*`/`midiOut*` | ALSA sequencer. |
| `speech` | SAPI 5 `ISpVoice` speaking into a memory stream | Unsupported: speech-dispatcher speaks to the output itself, and eSpeak NG is GPL. |
| `camera` | Media Foundation source readers (`MFEnumDeviceSources`, NV12 output) and the webcam consent store | V4L2, converting to NV12. |
| `media_codec` | Media Foundation encoder transforms (`MFTEnumEx`: H.264, HEVC and AAC; the system's own and the drivers' hardware encoders) | GStreamer, opened at run time, with the system's own plug-ins (software, VA-API, V4L2 memory-to-memory, as installed); none listed otherwise. |
| `gpu` | Vulkan loader + `vkCreateWin32SurfaceKHR`; D2D, DirectWrite and WIC under CoreGraphics, CoreText and ImageIO | Vulkan with `VK_KHR_wayland_surface`/`xcb_surface` (Vulkan code is unchanged). The 2D stack needs a replacement for D2D/DirectWrite/WIC: Skia, or Cairo + FreeType + HarfBuzz + libpng/libjpeg, behind the same `gpu` area calls. This is the largest single piece of a port. |
| `debug` | SetUnhandledExceptionFilter and SetErrorMode, RtlLookupFunctionEntry/RtlVirtualUnwind, RtlCaptureStackBackTrace, GetModuleHandleEx | `sigaction` for SIGSEGV/SIGBUS/SIGILL/SIGFPE on an alternate stack, `backtrace()` or libunwind, `dladdr` for module and offset. |
| network policy (`ALCHEMY_NETWORK`) | in `src/alchemy/host/common/`, above the backends | unchanged: every backend inherits it. |

## fx engine host seams

The engine has its own seams under `src/fx/host/`. Their exact list and
state are in [FX_HOST_SEAMS.md](FX_HOST_SEAMS.md).

| Seam | Windows today | Linux |
| --- | --- | --- |
| Faults (guest memory faults, JIT traps) | vectored exception handler (VEH) | `sigaction(SIGSEGV/SIGBUS/SIGILL)` with `SA_SIGINFO` on an alternate signal stack; `ucontext_t` instead of `CONTEXT` |
| Calling convention of generated host code | Win64 (`jit_x64_windows.cpp`: shadow space, `rcx/rdx/r8/r9`, callee-saved `xmm6-15`) | System V AMD64 (`rdi/rsi/rdx/rcx/r8/r9`, no shadow space, no callee-saved xmm) on x64 hosts; AAPCS64 on arm64 hosts |
| Guest memory placeholders and views (VA = guest VA) | `VirtualAlloc2(MEM_RESERVE_PLACEHOLDER)` + `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` | `mmap(PROT_NONE, MAP_NORESERVE)` reservations, `mmap(MAP_FIXED_NOREPLACE)` / `MAP_FIXED` over them, `memfd` for shared and file-backed views, `mremap` |
| Thread context and TLS | `GetThreadContext`, TEB-based TLS | `pthread_getspecific`/`__thread`, `ucontext_t` from the signal handler |
| Code cache file mapping | file mapping of the code cache | `mmap` of the cache file (`MAP_SHARED`), `memfd` + dual mapping (RW and RX) if W^X is enforced |
| PE-specific pieces | unwind tables for generated code (`RtlAddFunctionTable`), SEH | `.eh_frame` registration (`__register_frame`) for generated code |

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
