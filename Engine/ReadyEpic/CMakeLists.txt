# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.24)

if(CMAKE_HOST_APPLE)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS deployment target")
endif()
project(ReadyEpic VERSION 1.0.0 LANGUAGES C CXX)

include(CTest)
find_package(ZLIB REQUIRED)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(steam_deps "${CMAKE_CURRENT_SOURCE_DIR}/../../Build/ReadySteamDeps/darwin-arm64")
set(READY_EPIC_JSON_INCLUDE "${steam_deps}/include" CACHE PATH "Pinned nlohmann JSON include")
set(READY_EPIC_JSON_LICENSE "${steam_deps}/notices/nlohmann_json/LICENSE.MIT"
    CACHE FILEPATH "Pinned nlohmann JSON license")
if(NOT EXISTS "${READY_EPIC_JSON_INCLUDE}/nlohmann/json.hpp" OR
   NOT EXISTS "${READY_EPIC_JSON_LICENSE}")
  message(FATAL_ERROR "Supply verified nlohmann JSON 3.11.3 headers and LICENSE.MIT; see ReadyEpic/README.md")
endif()

if(APPLE)
  execute_process(COMMAND /usr/bin/xcrun --show-sdk-path
    OUTPUT_VARIABLE sdk OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  set(curl_library "${sdk}/usr/lib/libcurl.tbd")
else()
  find_package(CURL REQUIRED)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  set(curl_library CURL::libcurl)
endif()

add_library(ReadyEpicCore STATIC
  src/Core/Dispatch.cpp
  src/Core/HTTP.cpp
  src/Core/Session.cpp
  src/Core/OAuth.cpp
  src/Core/Store.cpp
  src/Cloud/CloudFiles.cpp
  src/Cloud/EpicCloud.cpp
  src/Cloud/SaveFormat.cpp
  src/Content/BuildPatch.cpp
  src/Content/EpicPayload.cpp
  src/Content/EpicContent.cpp
  src/Social/EpicSocial.cpp
)
target_include_directories(ReadyEpicCore PUBLIC src)
target_include_directories(ReadyEpicCore SYSTEM PUBLIC "${READY_EPIC_JSON_INCLUDE}")
target_link_libraries(ReadyEpicCore PUBLIC "${curl_library}" ZLIB::ZLIB)
if(APPLE)
  target_sources(ReadyEpicCore PRIVATE ../../SessionHost/InstallationLease.c)
  target_link_libraries(ReadyEpicCore PUBLIC "-framework CoreFoundation")
else()
  target_link_libraries(ReadyEpicCore PUBLIC OpenSSL::Crypto)
endif()
set_target_properties(ReadyEpicCore PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

add_library(ReadyEpic SHARED src/Core/CABI.cpp include/ReadyEpic/ReadyEpic.h)
target_include_directories(ReadyEpic PUBLIC include)
target_link_libraries(ReadyEpic PRIVATE ReadyEpicCore)
set_target_properties(ReadyEpic PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

if(APPLE)
  set(epic_resources "${READY_EPIC_JSON_LICENSE}" "${CMAKE_CURRENT_SOURCE_DIR}/NOTICE"
                    "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSE")
  target_sources(ReadyEpic PRIVATE ${epic_resources})
  set_target_properties(ReadyEpic PROPERTIES
    FRAMEWORK TRUE
    FRAMEWORK_VERSION A
    MACOSX_FRAMEWORK_IDENTIFIER "app.ready.ReadyEpic"
    MACOSX_FRAMEWORK_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_FRAMEWORK_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    PUBLIC_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/include/ReadyEpic/ReadyEpic.h"
    RESOURCE "${epic_resources}"
    BUILD_WITH_INSTALL_NAME_DIR ON
    INSTALL_NAME_DIR "@rpath"
  )
  add_custom_command(TARGET ReadyEpic POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_DIR:ReadyEpic>/Versions/A/Modules"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/include/ReadyEpic/module.modulemap"
      "$<TARGET_BUNDLE_DIR:ReadyEpic>/Versions/A/Modules/module.modulemap"
    COMMAND "${CMAKE_COMMAND}" -E create_symlink
      "Versions/Current/Modules" "$<TARGET_BUNDLE_DIR:ReadyEpic>/Modules"
    VERBATIM
  )
endif()

if(BUILD_TESTING)
  add_executable(ReadyEpicCoreTests Tests/Core/EpicCoreTests.cpp)
  target_link_libraries(ReadyEpicCoreTests PRIVATE ReadyEpicCore ReadyEpic)
  add_test(NAME ReadyEpicCoreTests COMMAND ReadyEpicCoreTests)

  add_executable(ReadyEpicContentTests Tests/Content/EpicContentTests.cpp)
  target_link_libraries(ReadyEpicContentTests PRIVATE ReadyEpicCore)
  add_test(NAME ReadyEpicContentTests COMMAND ReadyEpicContentTests)

  add_executable(ReadyEpicSocialTests Tests/Social/EpicSocialTests.cpp)
  target_link_libraries(ReadyEpicSocialTests PRIVATE ReadyEpicCore)
  add_test(NAME ReadyEpicSocialTests COMMAND ReadyEpicSocialTests)
endif()

# A separately built process owns the optional Epic Online Services SDK.
# ReadyEpic and the store login continue to work without the proprietary SDK.
set(READY_EPIC_EOS_SDK "" CACHE PATH "Epic Online Services C SDK directory (macOS)")
if(APPLE AND READY_EPIC_EOS_SDK)
  enable_language(OBJCXX)
  set(eos_library "${READY_EPIC_EOS_SDK}/Bin/libEOSSDK-Mac-Shipping.dylib")
  if(NOT EXISTS "${READY_EPIC_EOS_SDK}/Include/eos_sdk.h" OR NOT EXISTS "${eos_library}")
    message(FATAL_ERROR "Select the SDK directory containing Include and Bin from the Epic C SDK")
  endif()
  add_executable(ReadyEpicInvites Tools/Invites/ReadyEpicInvites.cpp Tools/Invites/Configuration.mm)
  target_include_directories(ReadyEpicInvites SYSTEM PRIVATE "${READY_EPIC_EOS_SDK}/Include"
    "${READY_EPIC_EOS_SDK}/Include/Mac" "${READY_EPIC_JSON_INCLUDE}")
  target_link_libraries(ReadyEpicInvites PRIVATE "${eos_library}" "-framework CoreFoundation"
    "-framework Foundation" "-framework Security" "-framework LocalAuthentication")
  set_target_properties(ReadyEpicInvites PROPERTIES OBJCXX_STANDARD 20
    BUILD_WITH_INSTALL_RPATH YES INSTALL_RPATH "@executable_path/../Frameworks")
  add_custom_command(TARGET ReadyEpicInvites POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${eos_library}" "$<TARGET_FILE_DIR:ReadyEpicInvites>"
    VERBATIM)
endif()
