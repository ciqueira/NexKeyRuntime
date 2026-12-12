cmake_minimum_required(VERSION 3.20)

# Match MSVC runtime library (/MT, /MTd) for Windows builds
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(WIN32 AND NOT DEFINED CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_CONFIGURATION_TYPES "Release" CACHE STRING
    "Supported build configurations (matches published Release /MT SDK library)")
endif()

# Default macOS deployment target to 14.6 (Sonoma) unless explicitly overridden.
if(APPLE AND (NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET OR CMAKE_OSX_DEPLOYMENT_TARGET STREQUAL "") AND ("$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL ""))
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.6" CACHE STRING "Minimum macOS deployment version" FORCE)
endif()

project(nexkeyctl LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/NexKeyRuntimeSetup.cmake")
nexkey_setup_runtime()
nexkey_find_packager()

add_executable(nexkeyctl
  main.cpp
  RecoveryTool.cpp
  AttestTool.cpp
  Ed25519Sign.cpp
  third_party/monocypher/monocypher.c
  third_party/monocypher/monocypher-ed25519.c
)
target_compile_definitions(nexkeyctl PRIVATE NEXKEYRUNTIME_USE_MONOCYPHER)
target_include_directories(nexkeyctl PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
)

if(MSVC)
  set_source_files_properties(
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
    PROPERTIES COMPILE_OPTIONS "/w")
else()
  set_source_files_properties(
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
    PROPERTIES COMPILE_OPTIONS "-w")
endif()

target_link_libraries(nexkeyctl PRIVATE NexKeyRuntime::NexKeyRuntime)
if(TARGET NexKeyRuntime::Packager)
  target_link_libraries(nexkeyctl PRIVATE NexKeyRuntime::Packager)
endif()

if(WIN32)
  target_link_libraries(nexkeyctl PRIVATE advapi32 bcrypt shell32)
endif()
