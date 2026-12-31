# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.25)

if(CMAKE_HOST_APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS deployment target")
endif()

project(ReadySteam VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Never pick up Homebrew, MacPorts, or /usr/local libraries or headers.
set(CMAKE_IGNORE_PREFIX_PATH "/opt/homebrew;/usr/local;/opt/local")
set(CMAKE_IGNORE_PATH "/opt/homebrew;/usr/local;/opt/local")
set(CMAKE_FIND_USE_PACKAGE_REGISTRY OFF)
set(CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY OFF)
if(APPLE)
  set(CMAKE_FIND_FRAMEWORK LAST)
endif()

option(READY_STEAM_BUILD_TESTS "Build ReadySteam C++ unit tests" ON)
option(READY_STEAM_BUILD_CLI "Build ReadySteamDemoCLI smoke tool" ON)
option(READY_STEAM_BUILD_HOST "Build ReadySteamHost executable" OFF)
option(READY_STEAM_ENABLE_ASAN "Enable AddressSanitizer/UndefinedBehaviorSanitizer for debug/tests" OFF)

if(NOT DEFINED READY_STEAM_PRESET_NAME OR READY_STEAM_PRESET_NAME STREQUAL "")
  if(APPLE)
    if(CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
      set(READY_STEAM_PRESET_NAME "darwin-x86_64")
    else()
      set(READY_STEAM_PRESET_NAME "darwin-arm64")
    endif()
  elseif(WIN32)
    set(READY_STEAM_PRESET_NAME "windows-x64")
  else()
    set(READY_STEAM_PRESET_NAME "linux-x86_64")
  endif()
endif()

if(NOT DEFINED READY_STEAM_DEPS_DIR OR READY_STEAM_DEPS_DIR STREQUAL "")
  set(READY_STEAM_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../Build/ReadySteamDeps/${READY_STEAM_PRESET_NAME}")
endif()
get_filename_component(READY_STEAM_DEPS_DIR "${READY_STEAM_DEPS_DIR}" ABSOLUTE)

if(NOT EXISTS "${READY_STEAM_DEPS_DIR}")
  message(FATAL_ERROR
    "ReadySteam dependencies directory not found: ${READY_STEAM_DEPS_DIR}\n"
    "Run: python3 Engine/ReadySteam/Tools/build_deps.py --preset ${READY_STEAM_PRESET_NAME}"
  )
endif()

list(PREPEND CMAKE_PREFIX_PATH "${READY_STEAM_DEPS_DIR}")

# ---------------------------------------------------------------------------
# Pinned offline dependencies (zero Homebrew)
# ---------------------------------------------------------------------------
find_program(READY_STEAM_PROTOC_EXECUTABLE
  NAMES protoc
  PATHS "${READY_STEAM_DEPS_DIR}/host/bin" "${READY_STEAM_DEPS_DIR}/bin"
  NO_DEFAULT_PATH
  REQUIRED
)

# Resolve zlib before protobuf, curl and IXWebSocket import its target.
# zlib 1.3.1 installs no package config and also builds a Windows DLL.
# The Wine worker must link the actual static archive, never its import lib.
if(NOT APPLE)
  find_file(READY_STEAM_ZLIB_ARCHIVE
    NAMES libzlibstatic.a libz.a zlibstatic.lib
    PATHS "${READY_STEAM_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_path(READY_STEAM_ZLIB_HEADERS
    NAMES zlib.h PATHS "${READY_STEAM_DEPS_DIR}/include" NO_DEFAULT_PATH REQUIRED)
  set(ZLIB_LIBRARY "${READY_STEAM_ZLIB_ARCHIVE}")
  set(ZLIB_LIBRARY_RELEASE "${READY_STEAM_ZLIB_ARCHIVE}")
  set(ZLIB_INCLUDE_DIR "${READY_STEAM_ZLIB_HEADERS}")
endif()
find_package(ZLIB MODULE REQUIRED)

set(OPENSSL_ROOT_DIR "${READY_STEAM_DEPS_DIR}")
set(OPENSSL_USE_STATIC_LIBS TRUE)
find_package(OpenSSL REQUIRED)

find_package(absl CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(utf8_range CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(Protobuf CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(ixwebsocket CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(CURL CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(zstd CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(nlohmann_json CONFIG REQUIRED NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(doctest CONFIG QUIET NO_DEFAULT_PATH PATHS "${READY_STEAM_DEPS_DIR}")
find_package(Threads REQUIRED)


if(TARGET zstd::libzstd_static)
  set(READY_STEAM_ZSTD_TARGET zstd::libzstd_static)
elseif(TARGET zstd::libzstd)
  set(READY_STEAM_ZSTD_TARGET zstd::libzstd)
else()
  message(FATAL_ERROR "Could not locate zstd static target in ${READY_STEAM_DEPS_DIR}")
endif()

# ---------------------------------------------------------------------------
# Protobuf code generation (Tools/proto/*.proto -> ReadySteamProto)
# ---------------------------------------------------------------------------
set(READY_STEAM_PROTO_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Tools/proto")
set(READY_STEAM_PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/proto")
file(MAKE_DIRECTORY "${READY_STEAM_PROTO_GEN_DIR}")

file(GLOB READY_STEAM_PROTO_FILES CONFIGURE_DEPENDS "${READY_STEAM_PROTO_SRC_DIR}/*.proto")
if(NOT READY_STEAM_PROTO_FILES)
  message(FATAL_ERROR
    "No .proto files found in ${READY_STEAM_PROTO_SRC_DIR}. "
    "Run: python3 Engine/ReadySteam/Tools/build_deps.py --preset ${READY_STEAM_PRESET_NAME}"
  )
endif()

set(READY_STEAM_PROTO_SRCS "")
set(READY_STEAM_PROTO_HDRS "")
foreach(proto_file IN LISTS READY_STEAM_PROTO_FILES)
  get_filename_component(proto_name "${proto_file}" NAME_WE)
  # Preserve full filename stem (e.g. steammessages_auth.steamclient -> .pb.cc)
  get_filename_component(proto_filename "${proto_file}" NAME)
  string(REGEX REPLACE "\\.proto$" "" proto_stem "${proto_filename}")
  set(out_cc "${READY_STEAM_PROTO_GEN_DIR}/${proto_stem}.pb.cc")
  set(out_hh "${READY_STEAM_PROTO_GEN_DIR}/${proto_stem}.pb.h")
  add_custom_command(
    OUTPUT "${out_cc}" "${out_hh}"
    COMMAND "${READY_STEAM_PROTOC_EXECUTABLE}"
      "--cpp_out=${READY_STEAM_PROTO_GEN_DIR}"
      -I "${READY_STEAM_PROTO_SRC_DIR}"
      -I "${READY_STEAM_DEPS_DIR}/include"
      "${proto_file}"
    DEPENDS "${proto_file}" "${READY_STEAM_PROTOC_EXECUTABLE}"
    COMMENT "Generating C++ protobuf bindings for ${proto_filename}"
    VERBATIM
  )
  list(APPEND READY_STEAM_PROTO_SRCS "${out_cc}")
  list(APPEND READY_STEAM_PROTO_HDRS "${out_hh}")
endforeach()

add_library(ReadySteamProto STATIC ${READY_STEAM_PROTO_SRCS} ${READY_STEAM_PROTO_HDRS})
target_include_directories(ReadySteamProto
  PUBLIC
    "${READY_STEAM_PROTO_GEN_DIR}"
    "${READY_STEAM_DEPS_DIR}/include"
)
target_link_libraries(ReadySteamProto PUBLIC protobuf::libprotobuf)
set_target_properties(ReadySteamProto PROPERTIES
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

# ---------------------------------------------------------------------------
# ReadySteamCore static library (src/ + Platform/ + Transport/)
# ---------------------------------------------------------------------------
set(READY_STEAM_CORE_SOURCES "")
file(GLOB_RECURSE READY_STEAM_SRC_FILES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
)
list(APPEND READY_STEAM_CORE_SOURCES ${READY_STEAM_SRC_FILES})

file(GLOB_RECURSE READY_STEAM_TRANSPORT_FILES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/Transport/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/Transport/*.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/Transport/*.cpp"
)
list(APPEND READY_STEAM_CORE_SOURCES ${READY_STEAM_TRANSPORT_FILES})

if(APPLE)
  file(GLOB_RECURSE READY_STEAM_PLATFORM_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Darwin/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Darwin/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Darwin/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Darwin/*.mm"
  )
elseif(WIN32)
  file(GLOB_RECURSE READY_STEAM_PLATFORM_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Windows/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Windows/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Windows/*.cpp"
  )
else()
  file(GLOB_RECURSE READY_STEAM_PLATFORM_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Linux/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Linux/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform/Linux/*.cpp"
  )
endif()
list(APPEND READY_STEAM_CORE_SOURCES ${READY_STEAM_PLATFORM_FILES})

if(NOT READY_STEAM_CORE_SOURCES)
  set(_rs_placeholder "${CMAKE_CURRENT_BINARY_DIR}/generated/ReadySteamCorePlaceholder.cpp")
  file(WRITE "${_rs_placeholder}" "// SPDX-License-Identifier: GPL-3.0-only\nnamespace readysteam::detail { int placeholder_unit() { return 0; } }\n")
  list(APPEND READY_STEAM_CORE_SOURCES "${_rs_placeholder}")
endif()

add_library(ReadySteamCore STATIC ${READY_STEAM_CORE_SOURCES})
if(APPLE)
  target_sources(ReadySteamCore PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../SessionHost/InstallationLease.c")
endif()
target_include_directories(ReadySteamCore
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${READY_STEAM_PROTO_GEN_DIR}"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/Platform"
    "${CMAKE_CURRENT_SOURCE_DIR}/Transport"
)
target_link_libraries(ReadySteamCore
  PUBLIC
    ReadySteamProto
    OpenSSL::SSL
    OpenSSL::Crypto
    ixwebsocket::ixwebsocket
    CURL::libcurl
    ${READY_STEAM_ZSTD_TARGET}
    nlohmann_json::nlohmann_json
    ZLIB::ZLIB
    Threads::Threads
)
if(APPLE)
  target_link_libraries(ReadySteamCore
    PUBLIC
      "-framework Security"
      "-framework CoreFoundation"
      "-framework IOKit"
  )
elseif(WIN32)
  target_link_libraries(ReadySteamCore PUBLIC ws2_32 crypt32 bcrypt secur32 iphlpapi)
else()
  target_link_libraries(ReadySteamCore PUBLIC ${CMAKE_DL_LIBS})
endif()

set_target_properties(ReadySteamCore PROPERTIES
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(WIN32)
  target_compile_definitions(ReadySteamCore PUBLIC READYSTEAM_STATIC)
endif()

if(READY_STEAM_ENABLE_ASAN AND NOT WIN32)
  target_compile_options(ReadySteamCore PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(ReadySteamCore PUBLIC -fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Public ReadySteam library / Darwin Framework (GPL-3.0-only boundary)
# ---------------------------------------------------------------------------
set(READY_STEAM_PUBLIC_HEADERS
  "${CMAKE_CURRENT_SOURCE_DIR}/include/ReadySteam/ReadySteam.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/ReadySteam/ReadySteamTypes.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/ReadySteam/ReadySteamEvents.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/ReadySteam/ReadySteamVersion.h"
)

set(READY_STEAM_CSHIM "${CMAKE_CURRENT_SOURCE_DIR}/Bindings/C/ReadySteamCShim.c")

if(APPLE)
  add_library(ReadySteam SHARED ${READY_STEAM_CSHIM} ${READY_STEAM_PUBLIC_HEADERS})
  set_target_properties(ReadySteam PROPERTIES
    FRAMEWORK TRUE
    FRAMEWORK_VERSION A
    MACOSX_FRAMEWORK_IDENTIFIER "app.ready.ReadySteam"
    MACOSX_FRAMEWORK_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_FRAMEWORK_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    MACOSX_FRAMEWORK_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Bindings/C/Info.plist.in"
    PUBLIC_HEADER "${READY_STEAM_PUBLIC_HEADERS}"
    BUILD_WITH_INSTALL_NAME_DIR ON
    INSTALL_NAME_DIR "@rpath"
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
  )
  target_link_libraries(ReadySteam
    PRIVATE
      "$<LINK_LIBRARY:WHOLE_ARCHIVE,ReadySteamCore>"
  )
  target_include_directories(ReadySteam
    PUBLIC
      "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )
  add_custom_command(TARGET ReadySteam POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_DIR:ReadySteam>/Versions/A/Modules"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/Bindings/C/module.modulemap"
      "$<TARGET_BUNDLE_DIR:ReadySteam>/Versions/A/Modules/module.modulemap"
    COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_BUNDLE_DIR:ReadySteam>/Modules"
    COMMAND ${CMAKE_COMMAND} -E create_symlink
      "Versions/Current/Modules"
      "$<TARGET_BUNDLE_DIR:ReadySteam>/Modules"
    COMMENT "Installing ReadySteam.framework module.modulemap"
  )
elseif(WIN32)
  # Windows Host Single-PE Policy: static ReadySteam linked directly into ReadySteamHost.exe
  add_library(ReadySteam STATIC ${READY_STEAM_CSHIM} ${READY_STEAM_PUBLIC_HEADERS})
  target_compile_definitions(ReadySteam PUBLIC READYSTEAM_STATIC)
  target_link_libraries(ReadySteam PUBLIC ReadySteamCore)
  target_include_directories(ReadySteam PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
else()
  add_library(ReadySteam SHARED ${READY_STEAM_CSHIM} ${READY_STEAM_PUBLIC_HEADERS})
  set_target_properties(ReadySteam PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}"
  )
  target_link_libraries(ReadySteam
    PRIVATE
      "$<LINK_LIBRARY:WHOLE_ARCHIVE,ReadySteamCore>"
  )
  target_include_directories(ReadySteam PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
endif()

# ---------------------------------------------------------------------------
# Optional C++ Unit Tests, Demo CLI & Native Host
# ---------------------------------------------------------------------------
if(READY_STEAM_BUILD_TESTS)
  enable_testing()
  file(GLOB_RECURSE READY_STEAM_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Unit/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Unit/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Unit/*.cpp"
  )
  if(READY_STEAM_TEST_SOURCES AND doctest_FOUND)
    add_executable(ReadySteamTests ${READY_STEAM_TEST_SOURCES})
    target_link_libraries(ReadySteamTests
      PRIVATE
        ReadySteamCore
        doctest::doctest
    )
    target_include_directories(ReadySteamTests
      PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/Platform"
        "${CMAKE_CURRENT_SOURCE_DIR}/Transport"
    )
    if(READY_STEAM_ENABLE_ASAN AND NOT WIN32)
      target_compile_options(ReadySteamTests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
      target_link_options(ReadySteamTests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ReadySteamUnitTests COMMAND ReadySteamTests)
  endif()
endif()

if(READY_STEAM_BUILD_CLI)
  file(GLOB_RECURSE READY_STEAM_CLI_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamDemoCLI/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamDemoCLI/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamDemoCLI/*.cpp"
  )
  if(READY_STEAM_CLI_SOURCES)
    add_executable(ReadySteamDemoCLI ${READY_STEAM_CLI_SOURCES})
    target_link_libraries(ReadySteamDemoCLI PRIVATE ReadySteam)
    if(APPLE)
      set_target_properties(ReadySteamDemoCLI PROPERTIES
        BUILD_RPATH "@executable_path"
      )
    endif()
  endif()
endif()

if(READY_STEAM_BUILD_HOST)
  file(GLOB_RECURSE READY_STEAM_HOST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamHost/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamHost/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamHost/*.cpp"
  )
  if(READY_STEAM_HOST_SOURCES)
    add_executable(ReadySteamHost ${READY_STEAM_HOST_SOURCES})
    target_link_libraries(ReadySteamHost PRIVATE ReadySteamCore)
    target_include_directories(ReadySteamHost
      PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/Tools/ReadySteamHost"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/Platform"
        "${CMAKE_CURRENT_SOURCE_DIR}/Transport"
        "${CMAKE_CURRENT_SOURCE_DIR}/Transport/IPC"
    )
    if(WIN32)
      target_link_libraries(ReadySteamHost PRIVATE ole32 user32 advapi32 userenv)
      target_link_options(ReadySteamHost PRIVATE -static -static-libgcc -static-libstdc++)
    elseif(APPLE)
      set_target_properties(ReadySteamHost PROPERTIES BUILD_RPATH "@executable_path")
    else()
      set_target_properties(ReadySteamHost PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()
    if(READY_STEAM_ENABLE_ASAN AND NOT WIN32)
      target_compile_options(ReadySteamHost PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
      target_link_options(ReadySteamHost PRIVATE -fsanitize=address,undefined)
    endif()
  endif()
endif()
