cmake_minimum_required(VERSION 3.20)
project(alchemy_sdk_build LANGUAGES C)

# Exercise discovery and a configure-time compile/link/run in the guest.
if(CMAKE_CROSSCOMPILING OR NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
  message(FATAL_ERROR "Expected a native Darwin build with guest Clang")
endif()
include(CheckCSourceRuns)
check_c_source_runs([=[
  #include <sys/utsname.h>
  #include <string.h>
  int main(void) {
    struct utsname u;
    return uname(&u) || strcmp(u.sysname, "Darwin") || strcmp(u.machine, "arm64");
  }
]=] GUEST_UNAME_WORKS)
if(NOT GUEST_UNAME_WORKS)
  message(FATAL_ERROR "Could not execute the ARM64 configure probe")
endif()

add_library(answer STATIC answer.c)
add_executable(hello main.c)
target_link_libraries(hello PRIVATE answer)
target_compile_definitions(hello PRIVATE
  GUEST_SYSTEM="${CMAKE_HOST_SYSTEM}"
  GUEST_CPU="${CMAKE_HOST_SYSTEM_PROCESSOR}")
enable_testing()
add_test(NAME sdk-hello COMMAND hello "two words")
