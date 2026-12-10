# Metal on Vulkan. Owner: A5 (src/alchemy/darwin/metal/). vulkan-1.dll is loaded at
# run time; only the Vulkan-Headers include directory is needed to build.
# Without the headers the provider compiles to an installer that keeps the
# headless Metal shells (no device).
if(ALCHEMY_VULKAN_INCLUDE)
    list(APPEND ALCHEMY_GUI_SOURCES
        src/alchemy/darwin/metal/install.cpp
        src/alchemy/darwin/metal/metal.cpp
        src/alchemy/darwin/metal/metal_objects.cpp
        src/alchemy/darwin/metal/metal_descriptors.cpp
        src/alchemy/darwin/metal/vulkan.cpp
        src/alchemy/darwin/metal/formats.cpp
        src/alchemy/darwin/metal/device.cpp
        src/alchemy/darwin/metal/gpu_identity.cpp
        src/alchemy/darwin/metal/resources.cpp
        src/alchemy/darwin/metal/pipeline.cpp
        src/alchemy/darwin/metal/commands.cpp
        src/alchemy/darwin/metal/quartzcore_link.cpp
        src/alchemy/darwin/metal/surface_textures.cpp
        src/alchemy/darwin/metal/external_memory.cpp
        src/alchemy/darwin/metal/shared_events.cpp
        src/alchemy/darwin/metal/residency.cpp
        src/alchemy/darwin/metal/bindless.cpp
        # newLibraryWithData: through the AIR translator DLL, when present
        # (external/m2v-capi, LGPL, loaded at run time; THIRD_PARTY_NOTICES.md).
        src/alchemy/darwin/metal/json.cpp
        src/alchemy/darwin/metal/air_translator.cpp
        src/alchemy/darwin/metal/foreign_pipeline.cpp
        src/alchemy/darwin/metal/commands_foreign.cpp)
    list(APPEND ALCHEMY_GUI_INCLUDE_DIRECTORIES "${ALCHEMY_VULKAN_INCLUDE}")
    list(APPEND ALCHEMY_GUI_COMPILE_DEFINITIONS ALCHEMY_HAVE_VULKAN_HEADERS=1)
else()
    list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/metal/metal_unavailable.cpp)
endif()
# MetalKit (MTKView, MTKTextureLoader) and Metal device discovery with the
# CoreGraphics display's Metal device; built with or without Vulkan headers.
list(APPEND ALCHEMY_GUI_SOURCES
    src/alchemy/darwin/metal/metalkit.cpp
    src/alchemy/darwin/metal/metal_display.cpp)

# glslangValidator compiles the test shaders (GLSL written to the MSL
# contract's resource model) to SPIR-V word arrays at build time.
find_program(ALCHEMY_GLSLANG_VALIDATOR glslangValidator HINTS ${alchemy_gui_vulkan_bin_hints}
    DOC "glslangValidator for the Metal-on-Vulkan tests (test-only)")

# Headless shell (src/alchemy/darwin/shells.hpp): alchemy.exe's answers for
# names this framework's GUI provider owns in alchemy-fx, where the _fx twin
# defines the same entry point empty.
# Without the Vulkan headers metal_objects.cpp is not built, so alchemy-fx keeps the
# headless shell too: MTLCreateSystemDefaultDevice answers nil there as well.
target_sources(alchemy_core PRIVATE src/alchemy/darwin/metal/metal_headless.cpp)
if(ALCHEMY_VULKAN_INCLUDE)
    list(APPEND ALCHEMY_HEADLESS_ONLY_SOURCES src/alchemy/darwin/metal/metal_headless.cpp)
    list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/metal/metal_fx.cpp)
endif()

function(alchemy_gui_metal_tests)
    alchemy_gui_add_unit_test(alchemy_metal_smoke src/alchemy/darwin/metal/tests/metal_smoke_tests.cpp)
    if(NOT ALCHEMY_VULKAN_INCLUDE)
        return()
    endif()
    # The guest-visible objects through the Objective-C runtime (device
    # identity, descriptors, events); device parts skip without a GPU.
    alchemy_gui_add_unit_test(alchemy_metal_objects src/alchemy/darwin/metal/tests/metal_objects_tests.cpp TIMEOUT 120)
    # g2 (Chrome stage 4): libraries, functions, pipelines and argument encoders through the runtime.
    alchemy_gui_add_unit_test(alchemy_metal_libraries src/alchemy/darwin/metal/tests/metal_library_tests.cpp TIMEOUT 180)
    # g3: host memory imported into the device (external_memory.cpp); 77 without the extension.
    alchemy_gui_add_unit_test(alchemy_metal_external_memory src/alchemy/darwin/metal/tests/external_memory_tests.cpp TIMEOUT 120)
    set_tests_properties(alchemy_metal_external_memory PROPERTIES SKIP_RETURN_CODE 77)
    alchemy_gui_add_unit_test(alchemy_metal_vulkan src/alchemy/darwin/metal/tests/metal_vulkan_tests.cpp TIMEOUT 120)
    # 77: no Vulkan 1.3 device on this machine (reported, not a failure).
    set_tests_properties(alchemy_metal_vulkan PROPERTIES SKIP_RETURN_CODE 77)
    # A precompiled library through the AIR translator: every pipeline of a
    # dumped metallib becomes real VkPipelines. 77 (skipped) without a GPU,
    # without the translator DLL (scripts/m2v/build_capi.ps1) or without a
    # dumped library (ALCHEMY_MSL_DUMP's metallib-*.metallib; never in git).
    # Both are found in this checkout's artifacts/ or the main checkout's
    # (alchemy_local_artifact), so worktree gates run the test too; an empty
    # cached value is looked up again at every configure.
    if(WIN32)
        set(alchemy_m2v_capi_filename "m2v_capi.dll")
    else()
        set(alchemy_m2v_capi_filename "libm2v_capi.so")
    endif()
    alchemy_local_artifact(alchemy_m2v_capi_default "m2v-capi/${alchemy_m2v_capi_filename}")
    set(ALCHEMY_M2V_CAPI "${alchemy_m2v_capi_default}" CACHE FILEPATH
        "${alchemy_m2v_capi_filename} (scripts/m2v/build_capi.ps1) for precompiled metallib translation")
    if(NOT ALCHEMY_M2V_CAPI AND alchemy_m2v_capi_default)
        set_property(CACHE ALCHEMY_M2V_CAPI PROPERTY VALUE "${alchemy_m2v_capi_default}")
    endif()
    if(TARGET alchemy-fx AND ALCHEMY_M2V_CAPI AND EXISTS "${ALCHEMY_M2V_CAPI}")
        add_custom_command(TARGET alchemy-fx POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${ALCHEMY_M2V_CAPI}"
                "$<TARGET_FILE_DIR:alchemy-fx>/${alchemy_m2v_capi_filename}"
            COMMENT "Staging ${alchemy_m2v_capi_filename} beside alchemy-fx")
    endif()
    set(alchemy_m2v_test_library_default "")
    foreach(root IN LISTS alchemy_artifact_roots)
        file(GLOB alchemy_m2v_dumped_libraries "${root}/chrome-msl-corpus/*/metallib-*.metallib")
        if(alchemy_m2v_dumped_libraries)
            list(SORT alchemy_m2v_dumped_libraries)
            list(GET alchemy_m2v_dumped_libraries 0 alchemy_m2v_test_library_default)
            break()
        endif()
    endforeach()
    set(ALCHEMY_M2V_TEST_LIBRARY "${alchemy_m2v_test_library_default}" CACHE FILEPATH
        "A dumped metallib (ANGLE's, from ALCHEMY_MSL_DUMP) for the alchemy_metal_air test")
    if(NOT ALCHEMY_M2V_TEST_LIBRARY AND alchemy_m2v_test_library_default)
        set_property(CACHE ALCHEMY_M2V_TEST_LIBRARY PROPERTY VALUE "${alchemy_m2v_test_library_default}")
    endif()
    alchemy_gui_add_unit_test(alchemy_metal_air src/alchemy/darwin/metal/tests/metal_air_tests.cpp TIMEOUT 300)
    set_tests_properties(alchemy_metal_air PROPERTIES SKIP_RETURN_CODE 77
        ENVIRONMENT "ALCHEMY_M2V_CAPI=${ALCHEMY_M2V_CAPI};ALCHEMY_M2V_TEST_LIBRARY=${ALCHEMY_M2V_TEST_LIBRARY}")
    # alchemy_metal_libraries' precompiled-library case reads the same two.
    set_tests_properties(alchemy_metal_libraries PROPERTIES
        ENVIRONMENT "ALCHEMY_M2V_CAPI=${ALCHEMY_M2V_CAPI};ALCHEMY_M2V_TEST_LIBRARY=${ALCHEMY_M2V_TEST_LIBRARY}")
    if(ALCHEMY_GLSLANG_VALIDATOR)
        set(shader_dir "${CMAKE_CURRENT_BINARY_DIR}/alchemy_metal_shaders")
        file(MAKE_DIRECTORY "${shader_dir}")
        set(shader_headers)
        foreach(shader IN ITEMS scale.comp triangle.vert triangle.frag sample.frag fetch_write.frag fetch_read.frag
                argument_samplers.frag)
            string(REPLACE "." "_" variable "${shader}")
            set(header "${shader_dir}/${variable}.h")
            add_custom_command(OUTPUT "${header}"
                COMMAND "${ALCHEMY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 --vn "${variable}_spirv"
                    -o "${header}" "${PROJECT_SOURCE_DIR}/src/alchemy/darwin/metal/tests/shaders/${shader}"
                DEPENDS "${PROJECT_SOURCE_DIR}/src/alchemy/darwin/metal/tests/shaders/${shader}" VERBATIM)
            list(APPEND shader_headers "${header}")
        endforeach()
        target_sources(alchemy_metal_vulkan PRIVATE ${shader_headers})
        target_include_directories(alchemy_metal_vulkan PRIVATE "${shader_dir}")
        target_compile_definitions(alchemy_metal_vulkan PRIVATE ALCHEMY_METAL_TEST_SHADERS=1)
    endif()
    if(NOT ALCHEMY_GUI_FIXTURES_ENABLED)
        return()
    endif()
    # The guest-visible Metal interface end to end (prints "no device" and
    # passes on machines without a Vulkan 1.3 GPU). With the MSL compiler
    # (gui/a6-msl) it also builds compute and render pipelines from
    # newLibraryWithSource: and prints "kernel dispatched" / "triangle drawn";
    # once that compiler is merged, COMPLETE can require
    # "Alchemy Metal probe: (triangle drawn|no device)".
    alchemy_gui_object(metal_probe metal_probe.m)
    alchemy_gui_program(metal_probe metal_probe)
    add_custom_target(alchemy_metal_fixtures ALL DEPENDS "${macos_dir}/metal_probe")
    add_dependencies(alchemy_metal_fixtures alchemy_gui_link_stubs)
    alchemy_gui_add_fixture_test(alchemy_metal_probe "${macos_dir}/metal_probe"
        PROGRESS "Alchemy Metal probe: (device|no device)"
        COMPLETE "Alchemy Metal probe: (triangle drawn.*Alchemy Metal probe: done|no device)")
    # MetalKit's MTKView (metalkit.cpp): a delegate drawing on the view's own
    # frames (clear colour, depth attachment, read back), a resize the delegate
    # hears, and a paused subclass drawing in -drawRect: on -draw. Fully
    # cloaked and loopback-only. MetalKit gets its own link stub here.
    alchemy_gui_object(link_metalkit link_metalkit.m)
    add_custom_command(OUTPUT "${macos_dir}/link_metalkit.dylib"
        COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -dylib
            -install_name /System/Library/Frameworks/MetalKit.framework/Versions/A/MetalKit "${macos_dir}/link_metalkit.o"
            "${macos_dir}/link_appkit.dylib" "${macos_dir}/link_objc.dylib" "${macos_dir}/link_foundation.dylib"
            -o "${macos_dir}/link_metalkit.dylib"
        DEPENDS "${macos_dir}/link_metalkit.o" "${macos_dir}/link_appkit.dylib" VERBATIM)
    alchemy_gui_object(gui_metalkit_view gui_metalkit_view.m)
    set(metalkit_libc "${macos_dir}/gui_link_libc.dylib")   # quartzcore.cmake's stdio stub
    add_custom_command(OUTPUT "${macos_dir}/gui_metalkit_view"
        COMMAND "${ALCHEMY_LD64_LLD}" ${macos_link_options} -e _main -rpath @loader_path
            "${macos_dir}/gui_metalkit_view.o" ${ALCHEMY_GUI_LINK_STUBS} "${metalkit_libc}" "${macos_dir}/link_metalkit.dylib"
            -o "${macos_dir}/gui_metalkit_view"
        DEPENDS "${macos_dir}/gui_metalkit_view.o" ${ALCHEMY_GUI_LINK_STUBS} "${macos_dir}/link_metalkit.dylib" VERBATIM)
    add_custom_target(alchemy_metalkit_fixtures ALL DEPENDS "${macos_dir}/gui_metalkit_view")
    # gui_link_libc.dylib comes from the quartzcore fixtures (registered later, same condition).
    add_dependencies(alchemy_metalkit_fixtures alchemy_gui_link_stubs alchemy_gui_quartzcore_fixtures)
    alchemy_gui_add_fixture_test(alchemy_gui_metalkit_view "${macos_dir}/gui_metalkit_view"
        PROGRESS "gui_metalkit_view: start"
        COMPLETE "gui_metalkit_view: frame 3.*readback centre=0,0,255,255 corner=255,0,0,255.*depth=1.*size (400x300|800x600).*subclass centre=0,255,0,255 corner=0,255,0,255.*gui_metalkit_view: done")
    set_tests_properties(alchemy_gui_metalkit_view PROPERTIES
        ENVIRONMENT "ALCHEMY_GUI_CLOAK=1;ALCHEMY_GUI_NO_ACTIVATE=1;ALCHEMY_GUI_NO_CRASH_DIALOG=1;ALCHEMY_NETWORK=loopback")
endfunction()
alchemy_gui_register_tests(alchemy_gui_metal_tests)

# Moved from darwin/identities/qt_imports.cpp: the MTLStageInputOutputDescriptor
# class shell (the support kit).
list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/metal/stage_input_output_shell.cpp)

# Headless framework set (both builds; darwin/headless_additions.hpp), moved
# from darwin/identities/frameworks.cpp:
target_sources(alchemy_core PRIVATE
    src/alchemy/darwin/metal/base_classes.cpp)
