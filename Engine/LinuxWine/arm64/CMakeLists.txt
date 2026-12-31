# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.20)
project(ReadyLKDArm64 LANGUAGES C CXX)

set(DYNARMIC_FRONTENDS "A64" CACHE STRING "")
set(DYNARMIC_TESTS OFF CACHE BOOL "")
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "")
set(DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT ON CACHE BOOL "")
# The bundled fmt predates the strict constexpr evaluation in Apple Clang.
add_compile_definitions(FMT_CONSTEVAL=)
add_subdirectory("${DYNARMIC_SOURCE}" dynarmic EXCLUDE_FROM_ALL)
add_subdirectory("${LKD_SOURCE}/lkd" lkd EXCLUDE_FROM_ALL)
target_sources(lkd PRIVATE Namespaces.c Seccomp.c SocketHandoff.c)
target_include_directories(lkd PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${LKD_SOURCE}/lkd/src")

add_executable(ready-lkd-arm64
    Machine.cpp
    Runtime.cpp
    Signals.cpp
    Supervisor.cpp
    Syscalls.c
    "${LKD_SOURCE}/fexdarwin/src/LkdLoader.cpp"
    "${LKD_SOURCE}/fexdarwin/src/LkdShim.c"
)
target_compile_features(ready-lkd-arm64 PRIVATE cxx_std_20)
target_compile_options(ready-lkd-arm64 PRIVATE -Wall -Wextra -Werror -Wno-missing-field-initializers)
target_include_directories(ready-lkd-arm64 PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${LKD_SOURCE}/lkd/include"
    "${LKD_SOURCE}/lkd/src/include"
    "${LKD_SOURCE}/fexdarwin/include"
)
# LKD modules must override the weak stubs in the core.
target_link_libraries(ready-lkd-arm64 PRIVATE dynarmic "-Wl,-force_load,$<TARGET_FILE:lkd>")
target_link_options(ready-lkd-arm64 PRIVATE -Wl,-dead_strip)
add_dependencies(ready-lkd-arm64 lkd)
set_property(TARGET ready-lkd-arm64 APPEND PROPERTY LINK_DEPENDS $<TARGET_FILE:lkd>)
