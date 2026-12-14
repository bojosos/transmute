# Standalone Clang check. Adding ALCHEMY_FX enables windowless Mach-O execution.
cmake_minimum_required(VERSION 3.21)
find_program(ALCHEMY_CLANG clang REQUIRED)
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(NOT SDK_OUTPUT)
    set(SDK_OUTPUT "${root}/artifacts/sdk")
endif()
file(MAKE_DIRECTORY "${SDK_OUTPUT}")
execute_process(COMMAND "${ALCHEMY_CLANG}" -print-resource-dir OUTPUT_VARIABLE resource
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
set(flags -target arm64-apple-macos11 -march=armv8-a -mcpu=generic
    -nostdinc -isystem "${resource}/include" -I "${root}/runtime/include"
    -Wall -Wextra -Werror -fno-stack-protector -fno-builtin -fno-exceptions -O1)
if(ALCHEMY_FX)
    get_filename_component(clang_bin "${ALCHEMY_CLANG}" DIRECTORY)
    find_program(ALCHEMY_LD64_LLD ld64.lld HINTS "${clang_bin}" REQUIRED)
endif()

function(sdk_program source marker)
    get_filename_component(name "${source}" NAME_WE)
    set(program "${SDK_OUTPUT}/${name}")
    execute_process(COMMAND "${ALCHEMY_CLANG}" ${flags} ${ARGN} -c "${CMAKE_CURRENT_LIST_DIR}/${source}"
        -o "${program}.o" RESULT_VARIABLE status)
    if(NOT status STREQUAL "0")
        set_property(GLOBAL APPEND PROPERTY sdk_failures "${source} compile (${status})")
        return()
    endif()
    if(ALCHEMY_FX)
        # The C graphics frameworks need explicit dependencies in the Mach-O.
        # Foundation, libobjc and libSystem are available through flat lookup.
        set(libraries)
        if(name STREQUAL "graphics")
            set(libraries "${CMAKE_CURRENT_LIST_DIR}/CoreGraphics.tbd" "${CMAKE_CURRENT_LIST_DIR}/CoreServices.tbd"
                "${CMAKE_CURRENT_LIST_DIR}/ImageIO.tbd")
        endif()
        execute_process(COMMAND "${ALCHEMY_LD64_LLD}" -arch arm64 -platform_version macos 11.0 11.0
            -fixup_chains -e _main -undefined dynamic_lookup "${program}.o" ${libraries} -o "${program}"
            RESULT_VARIABLE status)
        if(NOT status STREQUAL "0")
            set_property(GLOBAL APPEND PROPERTY sdk_failures "${source} link (${status})")
            return()
        endif()
        execute_process(COMMAND "${ALCHEMY_FX}" "${program}" RESULT_VARIABLE status
            OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 110)
        if(NOT status STREQUAL "0" OR NOT output MATCHES "${marker}")
            set_property(GLOBAL APPEND PROPERTY sdk_failures "${source} run (${status})")
            message(STATUS "${name} expected '${marker}' (exit ${status})\n${output}\n${errors}")
        endif()
    endif()
endfunction()

sdk_program(foundation.m "SDK foundation passed" -fno-objc-exceptions -fno-blocks)
sdk_program(controls.m "SDK controls passed" -fno-objc-exceptions -fblocks)
sdk_program(graphics.c "SDK graphics passed" -std=c11)
sdk_program(directory.c "SDK directory passed" -std=c11)
sdk_program(abi.mm "SDK ABI passed" -std=c++17 -fno-objc-exceptions -fblocks -fobjc-arc)
execute_process(COMMAND "${ALCHEMY_CLANG}" ${flags} -fobjc-arc -fsyntax-only
    -Xclang -verify -Xclang -verify-ignore-unexpected=note "${CMAKE_CURRENT_LIST_DIR}/diagnostics.m"
    RESULT_VARIABLE status)
if(NOT status STREQUAL "0")
    set_property(GLOBAL APPEND PROPERTY sdk_failures "diagnostics.m (${status})")
endif()
get_property(failures GLOBAL PROPERTY sdk_failures)
if(failures)
    list(JOIN failures ", " summary)
    message(FATAL_ERROR "SDK verification failed for ${summary}")
endif()
message(STATUS "Alchemy arm64 SDK compile and diagnostic checks passed")
if(ALCHEMY_FX)
    message(STATUS "All five SDK guest programs passed")
endif()
