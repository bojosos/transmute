# Host OS layer (include/alchemy/host/, src/alchemy/host/): the macOS layer's
# only way to the operating system. One backend per build, chosen here:
#
#   ALCHEMY_HOST=win32   Windows (the default on Windows)
#   ALCHEMY_HOST=linux   Linux (docs/ALCHEMY_HOST_LINUX.md; in progress, so not
#                        yet the default off Windows)
#   ALCHEMY_HOST=null    every call fails with host::Error::unsupported; builds
#                        on any compiler and proves that no OS header leaks out
#                        of the backends (docs/ALCHEMY_HOST_LINUX.md)
#
# Sources, all globbed, so a new area file needs no edit here:
#   src/alchemy/host/common/*.cpp             every backend (network policy, ...)
#   src/alchemy/host/<backend>/*.cpp          the backend: alchemy_core (alchemy and alchemy-fx)
#   src/alchemy/host/<backend>/gui/*.cpp      areas only fx-only GUI providers use
#                                             (ui, audio, midi, gpu): ALCHEMY_GUI_SOURCES
# Included at the end of cmake/Alchemy.cmake, after AlchemyGui.cmake.
if(WIN32)
    set(alchemy_host_default win32)
else()
    set(alchemy_host_default null)
endif()
set(ALCHEMY_HOST "${alchemy_host_default}" CACHE STRING "Alchemy host OS backend (win32, linux, null)")
set_property(CACHE ALCHEMY_HOST PROPERTY STRINGS win32 linux null)
if(NOT IS_DIRECTORY "${PROJECT_SOURCE_DIR}/src/alchemy/host/${ALCHEMY_HOST}")
    message(FATAL_ERROR "ALCHEMY_HOST=${ALCHEMY_HOST}: no backend src/alchemy/host/${ALCHEMY_HOST}/")
endif()
message(STATUS "Alchemy host backend: ${ALCHEMY_HOST}")

file(GLOB alchemy_host_sources CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/src/alchemy/host/common/*.cpp"
    "${PROJECT_SOURCE_DIR}/src/alchemy/host/${ALCHEMY_HOST}/*.cpp")
target_sources(alchemy_core PRIVATE ${alchemy_host_sources})
string(TOUPPER "${ALCHEMY_HOST}" alchemy_host_upper)
target_compile_definitions(alchemy_core PUBLIC ALCHEMY_HOST_${alchemy_host_upper}=1)

# With the null backend the OS headers are poisoned for the macOS layer: a
# directory of same-named headers that #error comes first on alchemy_core's
# and alchemy_core_fx's include path (searched before the SDK), so a Windows
# null build fails on any OS include outside the backends. That, not merely
# compiling, is the boundary proof. The fx engine (src/fx) keeps its own host
# seams and is not poisoned.
set(ALCHEMY_HOST_POISON_DIRECTORY "")
if(ALCHEMY_HOST STREQUAL "null")
    set(ALCHEMY_HOST_POISON_DIRECTORY "${CMAKE_BINARY_DIR}/alchemy-host-poison")
    set(alchemy_host_poisoned windows.h winsock2.h ws2tcpip.h mswsock.h afunix.h winhttp.h wininet.h bcrypt.h ncrypt.h
                              wincrypt.h schannel.h sspi.h security.h mmdeviceapi.h audioclient.h functiondiscoverykeys_devpkey.h
                              mmsystem.h mmreg.h d2d1.h d2d1_1.h d2d1_1helper.h dwrite.h dwrite_3.h wincodec.h dwmapi.h
                              d3d11.h dxgi.h mfapi.h mferror.h mfidl.h mftransform.h codecapi.h
                              shlobj.h shellapi.h shlwapi.h shobjidl.h objbase.h combaseapi.h ole2.h oleauto.h propidl.h
                              propvarutil.h iphlpapi.h windns.h winternl.h winioctl.h psapi.h tlhelp32.h sddl.h aclapi.h
                              commctrl.h imm.h windowsx.h spellcheck.h realtimeapiset.h vulkan/vulkan_win32.h wrl/client.h
                              dlfcn.h sys/mman.h sys/socket.h netinet/in.h arpa/inet.h)
    # On POSIX hosts the C++ standard library includes <unistd.h> and
    # <pthread.h> itself (libstdc++'s gthr-posix.h), so only Windows poisons
    # them; elsewhere scripts/check_host_boundary.ps1's scan covers them.
    if(WIN32)
        list(APPEND alchemy_host_poisoned unistd.h pthread.h)
    endif()
    # Write poison headers only if missing or changed so incremental null builds stay fast.
    foreach(header IN LISTS alchemy_host_poisoned)
        set(poison_path "${ALCHEMY_HOST_POISON_DIRECTORY}/${header}")
        set(poison_tmp "${poison_path}.tmp")
        set(poison_content "#error \"<${header}> is an OS header: only src/alchemy/host/<backend>/ may include it (ALCHEMY_HOST=null boundary check)\"\n")
        file(WRITE "${poison_tmp}" "${poison_content}")
        if(EXISTS "${poison_path}")
            file(SHA256 "${poison_path}" existing_hash)
            file(SHA256 "${poison_tmp}" new_hash)
            if(existing_hash STREQUAL new_hash)
                file(REMOVE "${poison_tmp}")
                continue()
            endif()
        endif()
        file(RENAME "${poison_tmp}" "${poison_path}")
    endforeach()
    # Remove any stale poison header no longer in the list.
    file(GLOB_RECURSE existing_poisons RELATIVE "${ALCHEMY_HOST_POISON_DIRECTORY}" "${ALCHEMY_HOST_POISON_DIRECTORY}/*.h")
    foreach(existing IN LISTS existing_poisons)
        if(NOT existing IN_LIST alchemy_host_poisoned)
            file(REMOVE "${ALCHEMY_HOST_POISON_DIRECTORY}/${existing}")
        endif()
    endforeach()
    target_include_directories(alchemy_core BEFORE PRIVATE "${ALCHEMY_HOST_POISON_DIRECTORY}")
endif()

file(GLOB alchemy_host_gui_sources CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/src/alchemy/host/${ALCHEMY_HOST}/gui/*.cpp")
list(APPEND ALCHEMY_GUI_SOURCES ${alchemy_host_gui_sources})
# The Linux GUI areas speak native Wayland (wayland_window_server.cpp loads
# libwayland-client.so.0 and libwayland-cursor.so.0 at run time via dlopen,
# needing no extra dev packages) and X11 through XCB, with xkbcommon for
# keyboards, RandR for screens, XFixes for clipboard changes, Render for colour
# cursors and ScreenSaver for idle time (`apt install libxcb1-dev libxcb-xkb-dev
# libxcb-cursor-dev libxcb-icccm4-dev libxcb-randr0-dev libxcb-xfixes0-dev
# libxcb-render0-dev libxcb-render-util0-dev libxcb-screensaver0-dev
# libxkbcommon-dev libxkbcommon-x11-dev`).
if(ALCHEMY_HOST STREQUAL "linux" AND alchemy_host_gui_sources)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALCHEMY_X11 REQUIRED IMPORTED_TARGET xcb xcb-xkb xcb-cursor xcb-icccm xcb-randr xcb-xfixes
        xcb-render xcb-renderutil xcb-screensaver xkbcommon xkbcommon-x11)
    list(APPEND ALCHEMY_GUI_LINK_LIBRARIES PkgConfig::ALCHEMY_X11)
endif()

# Linux areas crypto and http (fw-foundation): OpenSSL 3 (libcrypto, libssl) and libcurl.
if(ALCHEMY_HOST STREQUAL "linux")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALCHEMY_LINUX_NET REQUIRED IMPORTED_TARGET libcurl openssl)
    target_link_libraries(alchemy_core PRIVATE PkgConfig::ALCHEMY_LINUX_NET)
    # alchemy_core_fx compiles alchemy_core's sources again (cmake/AlchemyFx.cmake)
    # and links these too.
    list(APPEND ALCHEMY_HOST_LINK_LIBRARIES PkgConfig::ALCHEMY_LINUX_NET)
endif()

if(BUILD_TESTING)
    add_executable(alchemy_host_tests src/alchemy/host/tests/host_tests.cpp)
    target_link_libraries(alchemy_host_tests PRIVATE alchemy_core)
    add_test(NAME alchemy_host COMMAND alchemy_host_tests)
endif()

# The boundary: outside the backends (and fx's own seams, src/fx/host/) no
# source includes an OS header. scripts/check_host_boundary.ps1 lists any
# that do; the test fails while one is left that is not in the script's
# documented allowance.
if(BUILD_TESTING AND WIN32)
    find_program(alchemy_host_powershell NAMES powershell pwsh)
    if(alchemy_host_powershell)
        add_test(NAME alchemy_host_boundary
            COMMAND "${alchemy_host_powershell}" -NoProfile -ExecutionPolicy Bypass
                -File "${PROJECT_SOURCE_DIR}/scripts/check_host_boundary.ps1" -Root "${PROJECT_SOURCE_DIR}")
    endif()
endif()

# fw-ui: the Linux canvas, fonts and images. Fonts are FreeType faces found
# through fontconfig; text layout is Pango's (HarfBuzz shaping, FriBidi,
# fontconfig fallback) over the same fontconfig configuration; 2D drawing
# is Cairo's (cairo-ft draws the glyphs). Image files: libpng, TurboJPEG,
# libtiff and giflib (`apt install libpango1.0-dev libturbojpeg0-dev
# libpng-dev libtiff-dev libgif-dev`).
if(ALCHEMY_HOST STREQUAL "linux" AND alchemy_host_gui_sources)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALCHEMY_LINUX_TEXT REQUIRED IMPORTED_TARGET freetype2 fontconfig harfbuzz pangoft2 cairo cairo-ft
                      libpng libturbojpeg libtiff-4)
    find_library(ALCHEMY_LINUX_GIF_LIBRARY gif REQUIRED)   # giflib has no pkg-config file
    list(APPEND ALCHEMY_GUI_LINK_LIBRARIES PkgConfig::ALCHEMY_LINUX_TEXT ${ALCHEMY_LINUX_GIF_LIBRARY})
endif()

# The Linux media areas (src/alchemy/host/linux/gui/audio.cpp, midi.cpp): PulseAudio's client library for audio
# (PipeWire and WSLg serve it too) and ALSA's sequencer for MIDI.
if(ALCHEMY_HOST STREQUAL "linux" AND alchemy_host_gui_sources)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALCHEMY_MEDIA REQUIRED IMPORTED_TARGET libpulse alsa)
    list(APPEND ALCHEMY_GUI_LINK_LIBRARIES PkgConfig::ALCHEMY_MEDIA)
endif()

# The Linux host codecs (src/alchemy/host/linux/gui/media_codec.cpp): GStreamer with the system's own plugins,
# opened at run time (dlopen), so only its headers are used to build (`apt install libgstreamer1.0-dev
# libgstreamer-plugins-base1.0-dev`); nothing links against it. Without the headers the file builds as "no host
# codecs".
if(ALCHEMY_HOST STREQUAL "linux" AND alchemy_host_gui_sources)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALCHEMY_GSTREAMER QUIET gstreamer-1.0 gstreamer-video-1.0 gstreamer-audio-1.0)
    if(ALCHEMY_GSTREAMER_FOUND)
        set(alchemy_gstreamer_options)
        foreach(dir IN LISTS ALCHEMY_GSTREAMER_INCLUDE_DIRS)
            # The default directory itself stays where the compiler has it (an -isystem /usr/include would put it ahead
            # of the C++ library's wrappers).
            if(NOT dir STREQUAL "/usr/include")
                list(APPEND alchemy_gstreamer_options "-isystem" "${dir}")
            endif()
        endforeach()
        set_source_files_properties("${PROJECT_SOURCE_DIR}/src/alchemy/host/linux/gui/media_codec.cpp" PROPERTIES
            COMPILE_OPTIONS "${alchemy_gstreamer_options}" COMPILE_DEFINITIONS ALCHEMY_HOST_GSTREAMER=1)
        list(APPEND ALCHEMY_GUI_LINK_LIBRARIES ${CMAKE_DL_LIBS})
    else()
        message(STATUS "GStreamer headers not found: the Linux host builds without host codecs")
    endif()
endif()
