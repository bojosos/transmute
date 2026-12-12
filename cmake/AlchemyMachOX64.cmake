# Keep the Intel interpreter on the checked reference memory backend. fx
# recompiles alchemy_core with a different address space and ARM64 engine.
add_library(alchemy_macho_x64 STATIC src/alchemy/macho_x64.cpp)
target_link_libraries(alchemy_macho_x64 PUBLIC alchemy_core)
add_executable(alchemy-x64 src/alchemy/macho_x64_main.cpp)
target_link_libraries(alchemy-x64 PRIVATE alchemy_macho_x64)
foreach(target IN ITEMS alchemy_macho_x64 alchemy-x64)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX /permissive-)
    else()
        target_compile_options(${target} PRIVATE ${ALCHEMY_GNU_WARNINGS})
    endif()
endforeach()

if(BUILD_TESTING)
    add_executable(alchemy_macho_x64_tests tests/alchemy_macho_x64_tests.cpp)
    target_link_libraries(alchemy_macho_x64_tests PRIVATE alchemy_macho_x64)
    add_test(NAME alchemy_macho_x64 COMMAND alchemy_macho_x64_tests)
    set_tests_properties(alchemy_macho_x64 PROPERTIES TIMEOUT 30)

    if(ALCHEMY_CLANG AND ALCHEMY_LD64_LLD AND NOT ALCHEMY_HOST STREQUAL "null")
        set(intel_dir "${CMAKE_CURRENT_BINARY_DIR}/macos-x64")
        file(MAKE_DIRECTORY "${intel_dir}")
        set(intel_programs hello startup weak_import strong_import unsupported_format intel_abi)
        foreach(name IN ITEMS link_system ${intel_programs})
            add_custom_command(OUTPUT "${intel_dir}/${name}.o"
                COMMAND "${ALCHEMY_CLANG}" --target=x86_64-apple-macos11
                    -ffreestanding -fno-builtin -fno-stack-protector -O1 -c
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/macos/${name}.c" -o "${intel_dir}/${name}.o"
                DEPENDS "tests/fixtures/macos/${name}.c" VERBATIM)
        endforeach()
        set(intel_link -arch x86_64 -platform_version macos 11.0 11.0 -fixup_chains)
        add_custom_command(OUTPUT "${intel_dir}/link_system.dylib"
            COMMAND "${ALCHEMY_LD64_LLD}" ${intel_link} -dylib -install_name /usr/lib/libSystem.B.dylib
                "${intel_dir}/link_system.o" -o "${intel_dir}/link_system.dylib"
            DEPENDS "${intel_dir}/link_system.o" VERBATIM)
        set(intel_fixtures)
        foreach(name IN LISTS intel_programs)
            add_custom_command(OUTPUT "${intel_dir}/${name}"
                COMMAND "${ALCHEMY_LD64_LLD}" ${intel_link} -e _main "${intel_dir}/${name}.o"
                    "${intel_dir}/link_system.dylib" -o "${intel_dir}/${name}"
                DEPENDS "${intel_dir}/${name}.o" "${intel_dir}/link_system.dylib" VERBATIM)
            list(APPEND intel_fixtures "${intel_dir}/${name}")
        endforeach()
        add_custom_target(alchemy_macho_x64_fixtures DEPENDS ${intel_fixtures})
        add_dependencies(alchemy_macho_x64_tests alchemy_macho_x64_fixtures)
        add_test(NAME alchemy_macho_x64_compiled COMMAND alchemy_macho_x64_tests "${intel_dir}")
        add_test(NAME alchemy_macho_x64_cli COMMAND alchemy-x64 "${intel_dir}/hello")
        set_tests_properties(alchemy_macho_x64_compiled alchemy_macho_x64_cli PROPERTIES TIMEOUT 30)
    endif()
endif()
