# Third-party notices

Transmute and Alchemy are MIT licensed ([LICENSE](LICENSE)). This file lists every
third-party component that the repository contains, that its build produces or
loads, or that the project uses as a tool. The verbatim license texts that the
guest runtimes ship with are in [runtime/THIRD_PARTY_NOTICES.md](runtime/THIRD_PARTY_NOTICES.md).

## In the repository

| Component | License | Where | Notes |
| --- | --- | --- | --- |
| [tsl::robin_map](https://github.com/Tessil/robin-map) v1.4.1 | MIT | `third_party/robin-map/` | Four headers and `LICENSE`, unmodified, hashes in `PROVENANCE.md`. Compiled into the host executables (`ALCHEMY_ROBIN_MAP`). |
| [swift-corelibs-foundation](https://github.com/swiftlang/swift-corelibs-foundation) `swift-6.4.0-RELEASE` (CF-Lite) | Apache-2.0 WITH Swift Runtime Library Exception | `third_party/swift-corelibs-foundation/` (`LICENSE` and `PROVENANCE.md`) | Parts of CoreFoundation's encoding database and string rules, rewritten in C++ inside `src/alchemy/darwin/corefoundation/` (the files are listed in `PROVENANCE.md`). No upstream file is vendored apart from the license. |
| [minimp3](https://github.com/lieff/minimp3) commit `ea99364f61c1` | CC0-1.0 | `third_party/minimp3/` | `minimp3.h`, `LICENSE` and three of the project's own conformance vectors (for the tests), unmodified, hashes in `PROVENANCE.md`. MPEG audio decoding, compiled into alchemy-fx (`cmake/darwin/media_codecs.cmake`). |
| [Opus](https://opus-codec.org/) 1.6.1 | BSD-3-Clause (royalty-free patent licences listed in `COPYING`) | `third_party/opus/` | The C sources the upstream build lists for the floating-point codec (no assembly, intrinsics or DNN), unmodified, hashes in `PROVENANCE.md`. Opus decoding, compiled into alchemy-fx. |
| [libFLAC](https://xiph.org/flac/) 1.5.0 | BSD-3-Clause | `third_party/flac/` | The library sources only (not the GPL-licensed tools), without intrinsics or Ogg, unmodified, hashes in `PROVENANCE.md`. FLAC decoding, compiled into alchemy-fx. |
| [Apple Lossless Audio Codec](https://github.com/macosforge/alac) commit `c38887c5c5e6` | Apache-2.0 | `third_party/alac/` | Apple's open-source ALAC encoder and decoder: `LICENSE` and the 18 files of `codec/` (not the sample utility). One change, marked in `codec/ALACDecoder.cpp` and described in `PROVENANCE.md`: partial frames longer than the frame length are rejected. Hashes in `PROVENANCE.md`. Apple Lossless decoding and encoding, compiled into alchemy-fx. |
| [OpenCombine](https://github.com/OpenCombine/OpenCombine) `0.14.0` (commit `8576f0d5`) | MIT | `third_party/opencombine/` | `LICENSE`, `Sources/OpenCombine` and `Sources/COpenCombineHelpers` only, produced from the release archive by `scripts/vendor_opencombine.py`: documentation comments removed, `OpenCombine.` qualifiers renamed `Combine.`, `@inlinable` removed (all recorded in `PROVENANCE.md` with the hashes). Built into the guest `Combine.framework` by `scripts/build_alchemy_swift.ps1`. |
| [libvpx](https://chromium.googlesource.com/webm/libvpx) v1.17.0 | BSD-3-Clause, with the WebM project's patent grant (`PATENTS`) | `third_party/libvpx/` | The VP8 and VP9 decoder C sources libvpx's makefiles select (generic C, high bit depth, no encoders), unmodified; `config/` is the generated configuration; four of the project's test vectors for the tests. Hashes in `PROVENANCE.md`. Compiled into alchemy-fx. |
| [dav1d](https://code.videolan.org/videolan/dav1d) 1.5.4 | BSD-2-Clause | `third_party/dav1d/` | The AV1 decoder C sources of dav1d's meson lists (no assembly), unmodified. Hashes in `PROVENANCE.md`. Compiled into alchemy-fx. |
| [libaom](https://aomedia.googlesource.com/aom) v3.15.2 test vectors | BSD-2-Clause, with the Alliance for Open Media Patent License 1.0 (`PATENTS`) | `third_party/libaom/` | Two AV1 decoder test vectors from libaom's test-data storage with their per-frame MD5s, and `LICENSE` and `PATENTS`, unmodified; URLs, sizes and hashes in `PROVENANCE.md`. Test data only: nothing is compiled. |
| [libxml2](https://gitlab.gnome.org/GNOME/libxml2) 2.15.4 | MIT (`dict.c` and `list.c`: ISC-style notices of the same terms) | `third_party/libxml2/` | The library sources the upstream CMake build lists for the enabled features, with the headers and `codegen` tables they include, all public headers and `Copyright`, unmodified, hashes in `PROVENANCE.md`. Built into the guest `/usr/lib/libxml2.2.dylib` by `scripts/build_alchemy_libxml2.ps1`. |
| [libxslt](https://gitlab.gnome.org/GNOME/libxslt) 1.1.45 (with libexslt 0.8.25) | MIT | `third_party/libxslt/` | The library sources of `libxslt/` and `libexslt/` the upstream CMake build lists, the headers they include, all public headers, the config templates and `Copyright`, unmodified, hashes in `PROVENANCE.md`. Built into the guest `/usr/lib/libxslt.1.dylib` and `/usr/lib/libexslt.0.dylib` by `scripts/build_alchemy_libxslt.ps1`. |
| [curl](https://curl.se/) 8.23.0 (libcurl) | curl (MIT-style) | `third_party/curl/` | `lib/Makefile.inc`, the library sources of its `CSOURCES` with the headers they include, the public headers of `third_party/curl/include/curl/` and `COPYING`, unmodified, hashes in `PROVENANCE.md`. Built into the guest `/usr/lib/libcurl.4.dylib` by `scripts/build_alchemy_libcurl.ps1`. |
| [libffi](https://github.com/libffi/libffi) 3.8.0 | MIT | `third_party/libffi/` | The common sources, the aarch64 port and `libffi.map.in`, unmodified, hashes in `PROVENANCE.md`. Built into the guest `/usr/lib/libffi.dylib` by `scripts/build_alchemy_libffi.ps1` (configuration in `runtime/libffi/`). |
| [SQLite](https://www.sqlite.org) 3.54.1 (amalgamation) | Public domain | `third_party/sqlite/` | `sqlite3.c`, `sqlite3.h` and `sqlite3ext.h`, unmodified, hashes in `PROVENANCE.md`. Built into the guest `/usr/lib/libsqlite3.dylib` by `scripts/build_alchemy_sqlite.ps1` (configuration in `runtime/sqlite/`). |
| [ICU4C](https://github.com/unicode-org/icu) 79.1, part of the common library | Unicode-3.0 (with the third-party notices in its `LICENSE`) | `third_party/icu/` | `LICENSE`, 68 sources and the headers of `source/common/`, and `source/data/in/uts46.nrm`, unmodified, hashes in `PROVENANCE.md`. Built into the guest `/usr/lib/libicucore.A.dylib` by `scripts/build_alchemy_icu.ps1`. |
| m2v-capi (project-authored) | **LGPL-3.0-or-later** | `external/m2v-capi/` | The C ABI over metal2vulkan, with its own `COPYING.LESSER` and `COPYING`. Not MIT, and not compiled into anything else: it builds a separate shared library (`m2v_capi.dll` on Windows, `libm2v_capi.so` on Linux; [below](#loaded-at-run-time-when-present-m2v_capidll--libm2v_capiso-metal2vulkan)). |

Nothing else is vendored. In particular:

* The Darwin, framework and Metal headers under `runtime/include/` and
  `runtime/msl/` are project-authored. They declare the public interface (names,
  structure layouts and enumeration values) and contain no Apple header text or code.
  The link-only fixture libraries under `tests/fixtures/macos/` are also project-authored.
* `src/fx/abi/generated/sigdb_table.inc` is generated by `tools/sigdb/sigdb.py`
  from the Windows SDK and MSVC headers on the build machine. It records only
  function names and parameter classes, and no header text.
* Codecs, hashes and formats (DEFLATE/zlib, CRC-32, SHA-2, JSON, ICC profiles and
  others) are independent implementations of the published standards.
* The test images and the MIDI file under `tests/fixtures/` and `src/**/fixtures/`
  were made by the project.

## Built locally into `artifacts/` (git-ignored, never committed)

These are guest ARM64 libraries that the `scripts/build_alchemy_*.ps1` scripts
build from pinned upstream sources. Each build copies the upstream license files
and `runtime/THIRD_PARTY_NOTICES.md` beside its outputs, and records hashes in
`provenance.json`.

| Component | License | Source |
| --- | --- | --- |
| libc++, libc++abi, libunwind, compiler-rt builtins (LLVM 19.1.5) | Apache-2.0 WITH LLVM-exception. libc++'s Ryu code also carries a Boost Software License 1.0 notice. | `llvmorg-19.1.5`, `scripts/build_alchemy_llvm.ps1` |
| Swift standard library and runtime, libdispatch (Swift 6.2) | Apache-2.0 WITH Swift-exception (libdispatch: Apache-2.0) | `swift-6.2-RELEASE`, `scripts/build_alchemy_swift.ps1` |
| Combine.framework from OpenCombine 0.14.0 (`third_party/opencombine/`) | MIT | `scripts/build_alchemy_swift.ps1` |
| Expat 2.8.5 | MIT | `R_2_8_5`, `scripts/build_alchemy_expat.ps1` |
| libxml2 2.15.4 (`third_party/libxml2/`) | MIT | `scripts/build_alchemy_libxml2.ps1` |
| libxslt 1.1.45 and libexslt 0.8.25 (`third_party/libxslt/`) | MIT | `scripts/build_alchemy_libxslt.ps1` |
| libcurl 8.23.0 (`third_party/curl/`) | curl (MIT-style) | `scripts/build_alchemy_libcurl.ps1` |
| libffi 3.8.0 (`third_party/libffi/`) | MIT | `scripts/build_alchemy_libffi.ps1` |
| SQLite 3.54.1 (`third_party/sqlite/`) | Public domain | `scripts/build_alchemy_sqlite.ps1` |
| ICU4C 79.1, part (`third_party/icu/`) | Unicode-3.0 | `scripts/build_alchemy_icu.ps1` |
| CPython 3.11 embedding launcher (optional) | PSF-2.0 | Built from a CPython the user supplies, by `scripts/build_alchemy_python.ps1`. It keeps CPython's license files and is never redistributed. |

Applications that are run or audited (Chrome, Blender, QLab and others) are
installed by the user into `artifacts/` from their official downloads. They are
never committed, and no part of them is copied into the repository.

## Loaded from the host system at run time (not redistributed)

### Windows host

| Component | License | Use |
| --- | --- | --- |
| `libclang.dll` (LLVM 19.1.5, Visual Studio's bundled LLVM) | Apache-2.0 WITH LLVM-exception | MSL front end of the MSL-to-SPIR-V compiler |
| `clang-c` headers (LLVM 19.1.5) | Apache-2.0 WITH LLVM-exception | Build-time declarations for libclang |
| Vulkan loader `vulkan-1.dll` | Apache-2.0 | Metal on Vulkan |
| Vulkan-Headers (LunarG Vulkan SDK) | Apache-2.0 OR MIT | Build-time declarations |
| ICU, the system copy of Windows 10 1903 and later (`System32\icu.dll`) | The ICU license (Unicode, Inc.) | `host::icu` (`include/alchemy/host/icu.hpp`): string encodings, transforms, case mapping and text breaks for CoreFoundation and Foundation. The host's copy is loaded; nothing from ICU is in the repository. |

### Linux host (`ALCHEMY_HOST=linux`)

The Linux host backend links or `dlopen`s standard distribution libraries on the
host machine (see `cmake/AlchemyHost.cmake` and `.github/workflows/ci.yml`);
none of them are vendored or redistributed in this repository:

* **Windowing, 2D, fonts and images:** XCB, xkbcommon, Cairo, Pango, FreeType,
  fontconfig, HarfBuzz, libpng, libjpeg-turbo, libtiff, giflib, and optional
  runtime-loaded `libwayland-client.so.0`, `libwayland-cursor.so.0`,
  `libxcb-xinput.so.0`, `libgtk-3.so.0`, and Hunspell.
* **Graphics:** system Vulkan loader (`libvulkan.so.1`), Mesa/EGL
  (`libEGL.so.1` via `dlopen`), and Clang/LLVM for MSL compilation.
* **Networking, security, locale and media:** OpenSSL 3, libcurl, system ICU
  (`libicuuc`/`libicui18n`), PulseAudio client library, ALSA sequencer, and
  optional runtime-loaded `libavahi-client.so.3`, `libsecret`, and GStreamer
  plug-ins.

## Tools used, not shipped

| Tool | License | Use |
| --- | --- | --- |
| [sccache](https://github.com/mozilla/sccache) 0.18.0 / [ccache](https://ccache.dev/) | Apache-2.0 / GPL-3.0-or-later | Optional shared compiler caches (`TRANSMUTE_COMPILER_CACHE` on Windows, `ccache` on Linux; [docs/ALCHEMY_BUILD.md](docs/ALCHEMY_BUILD.md)) |
| MSVC, Windows SDK, CMake, Ninja | their own licenses | Windows host build |
| Clang and LLD (Visual Studio LLVM on Windows; LLVM 21 on Linux) | Apache-2.0 WITH LLVM-exception | Host build (Linux), ARM64 PE and Mach-O test fixtures, guest runtimes |
| Swift 6.2 Windows toolchain (swift.org) | Apache-2.0 WITH Swift-exception | Builds the guest Swift runtime and fixtures |
| SPIRV-Tools `spirv-val`, glslang `glslangValidator` (Vulkan SDK) | Apache-2.0 (glslang: BSD-3-Clause and others) | Shader validation in tests |

## Loaded at run time when present: m2v_capi.dll / libm2v_capi.so (metal2vulkan)

`-[MTLDevice newLibraryWithData:error:]` (precompiled Metal libraries; ANGLE's built-in shaders in
Chrome) is translated by [metal2vulkan](https://github.com/steelbrain/metal2vulkan), a Rust
AIR-to-SPIR-V translator. It is used only through `m2v_capi.dll` (Windows) or `libm2v_capi.so` (Linux):
* **What it is:** a separate shared library built from `external/m2v-capi/` by
  `scripts/m2v/build_capi.ps1` (Windows) or `scripts/m2v/build_capi.sh` (Linux) into
  the git-ignored `artifacts/m2v-capi/`. Neither CI nor the default build builds it.
* **How Alchemy uses it:** alchemy-fx loads it by name at run time (`ALCHEMY_M2V_CAPI`, or next to
  the executable) through `host::gpu::air_translator_symbol`, and calls its C ABI
  (`src/alchemy/darwin/metal/air_translator.cpp` declares those entry points itself).
* **Without it:** `newLibraryWithData:` fails explicitly, as it did before.

Alchemy never links it, and no metal2vulkan source, table or header is in the MIT tree. The wrapper
(LGPL) calls metal2vulkan's public API. Alchemy's MIT code knows only the wrapper's C ABI and the
plain-data JSON forms that ABI documents.

| Component | Version | License | Role |
| --- | --- | --- | --- |
| m2v-capi | 0.1.0 (`external/m2v-capi/`) | LGPL-3.0-or-later | the C ABI wrapper (project-authored) |
| [metal2vulkan](https://github.com/steelbrain/metal2vulkan), metal2vulkan-air | 0.2.0 at `4d695b78aedb060402383bf1b57f51bb2901ccd8` (`development`) | GPL-2.0-or-later OR LGPL-3.0-or-later; used under **LGPL-3.0-or-later** | the translator |
| [ash](https://github.com/ash-rs/ash) | 0.38.0+1.3.281 | MIT OR Apache-2.0 | Vulkan types, the device query |
| [serde](https://github.com/serde-rs/serde), serde_core | 1.0.229 | MIT OR Apache-2.0 | serialization |
| [serde_json](https://github.com/serde-rs/json) | 1.0.154 | MIT OR Apache-2.0 | JSON |
| [sha2](https://github.com/RustCrypto/hashes) 0.11.1, digest 0.11.3, block-buffer 0.12.1, crypto-common 0.2.2, cpufeatures 0.3.1, [hybrid-array](https://github.com/RustCrypto/hybrid-array) 0.4.15 | as listed | MIT OR Apache-2.0 | content hashes |
| [typenum](https://github.com/paholg/typenum) | 1.20.1 | MIT OR Apache-2.0 | (sha2) |
| [cfg-if](https://github.com/rust-lang/cfg-if) | 1.0.5 | MIT OR Apache-2.0 | |
| [libc](https://github.com/rust-lang/libc) | 0.2.191 | MIT OR Apache-2.0 | (ash) |
| [itoa](https://github.com/dtolnay/itoa) | 1.0.18 | MIT OR Apache-2.0 | (serde_json) |
| [zmij](https://github.com/dtolnay/zmij) | 1.0.23 | MIT | (serde_json) |
| [memchr](https://github.com/BurntSushi/memchr) | 2.8.3 | Unlicense OR MIT | (serde_json) |
| [serde_derive](https://github.com/serde-rs/serde), [syn](https://github.com/dtolnay/syn) 3.0.9, [quote](https://github.com/dtolnay/quote) 1.0.47, [proc-macro2](https://github.com/dtolnay/proc-macro2) 1.0.107 | 1.0.229 | MIT OR Apache-2.0 | build time only (procedural macros) |
| [unicode-ident](https://github.com/dtolnay/unicode-ident) | 1.0.27 | (MIT OR Apache-2.0) AND Unicode-3.0 | build time only |

`external/m2v-capi/Cargo.lock` pins every version. Raising the metal2vulkan revision, or any
version, updates this table in the same change.

**Distributing the DLL with Alchemy** means conveying a Combined Work under LGPL-3.0, section 4. Nobody
distributes binaries today: the DLL is built locally. Before anyone does, these must hold:
* **Replaceable (4(d)(1)).** The DLL is loaded at run time through a documented C ABI. Users can
  rebuild it from source, with changes, and put theirs in its place, or point `ALCHEMY_M2V_CAPI` at it.
  Keep it a separate DLL: never link metal2vulkan statically into alchemy-fx.
* **Notices (4(a), 4(b)).** Ship `external/m2v-capi/COPYING.LESSER` and `COPYING` next to the DLL. State
  that alchemy-fx uses m2v-capi and metal2vulkan and that both are under the LGPL, for example in
  this file, shipped alongside.
* **Source (GPL-3.0 section 6 through the LGPL).** Offer the DLL's Corresponding Source with it:
  * this repository's `external/m2v-capi/` at the same commit;
  * metal2vulkan at the pinned revision;
  * every crate at its `Cargo.lock` version, which `cargo vendor` collects.

  The surest form is to ship that source next to the binary, or a written offer for it. Pointing
  only at upstream's GitHub relies on a third party keeping it available (section 6(d)).
* **Changes to metal2vulkan** stay LGPL, in a fork or upstream. They are never copied into `src/`.

Translating AIR touches the project's no-reverse-engineering policy. The user decided to adopt
metal2vulkan as a separately built library (2026-10-25). The translator's own AIR knowledge is
upstream's; Alchemy only calls its public API.
