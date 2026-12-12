# MetalFX (src/alchemy/darwin/metalfx/): see its README. See
# cmake/AlchemyDarwin.cmake for the fragment pattern.
list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/metalfx/install.cpp)
alchemy_gui_add_framework_case(metalfx src/alchemy/darwin/metalfx/tests/metalfx_tests.cpp)

# Embed the two project-authored compute kernels. No run-time compiler or
# vendor library is needed. A build without these tools keeps the descriptors.
if(ALCHEMY_VULKAN_INCLUDE AND ALCHEMY_GLSLANG_VALIDATOR)
    set(metalfx_dir "${CMAKE_CURRENT_BINARY_DIR}/alchemy_metalfx")
    file(MAKE_DIRECTORY "${metalfx_dir}")
    set(metalfx_source "${PROJECT_SOURCE_DIR}/src/alchemy/darwin/metalfx/scaler.comp")
    foreach(mode IN ITEMS spatial temporal)
        set(header "${metalfx_dir}/${mode}.h")
        add_custom_command(OUTPUT "${header}"
            COMMAND "${ALCHEMY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3
                "-DTEMPORAL=$<STREQUAL:${mode},temporal>" --vn "${mode}_spirv" -o "${header}" "${metalfx_source}"
            DEPENDS "${metalfx_source}" VERBATIM)
        list(APPEND ALCHEMY_GUI_SOURCES "${header}")
    endforeach()
    list(APPEND ALCHEMY_GUI_SOURCES src/alchemy/darwin/metalfx/scaler.cpp)
    set_source_files_properties(src/alchemy/darwin/metalfx/scaler.cpp PROPERTIES INCLUDE_DIRECTORIES "${metalfx_dir}")
    set_source_files_properties(src/alchemy/darwin/metalfx/install.cpp PROPERTIES COMPILE_DEFINITIONS ALCHEMY_METALFX_SCALERS=1)
    function(alchemy_gui_metalfx_tests)
        alchemy_gui_add_unit_test(alchemy_metal_scalers src/alchemy/darwin/metalfx/tests/scaler_tests.cpp TIMEOUT 120)
        set_tests_properties(alchemy_metal_scalers PROPERTIES SKIP_RETURN_CODE 77)
    endfunction()
    alchemy_gui_register_tests(alchemy_gui_metalfx_tests)
endif()
