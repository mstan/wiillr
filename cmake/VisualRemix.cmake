# SPDX-License-Identifier: GPL-3.0-or-later
# Optional Visual Remix presentation adapter (recomp-remix-api).
#
# Off by default. A build without this option contains none of the adapter,
# needs no extra submodule and behaves exactly as before. With it, the adapter
# stays inert until the player enables a data-only mod package that names the
# trusted plugin "wiillr.visual_remix". See docs/VISUAL_REMIX.md.
option(WIILLR_VISUAL_REMIX "Build the optional Visual Remix presentation adapter" OFF)
# The linked application is a GPL combined work (LICENSING.md). A core linked
# into a build you distribute must be offered under a GPL-compatible license,
# with its source.
set(RECOMP_REMIX_CORE_DIR "" CACHE PATH
  "Optional path to a remix core source tree (empty links the public stub)")
option(WIILLR_REMIX_SAMPLE_CORE
  "Link the small public recomp-remix-api sample core instead of the stub (public tests only)" OFF)
if(NOT WIILLR_VISUAL_REMIX)
  return()
endif()

# Not a required provider: only this option reads the submodule.
set(_wii_remix_api "${CMAKE_CURRENT_SOURCE_DIR}/external/recomp-remix-api")
if(NOT TARGET recomp-remix-api::headers)
  if(NOT EXISTS "${_wii_remix_api}/CMakeLists.txt")
    message(FATAL_ERROR
      "Missing recomp-remix-api submodule at '${_wii_remix_api}'. Run "
      "`git submodule update --init external/recomp-remix-api` and re-configure.")
  endif()
  # The API project's own tests stay out of this build. The sample core is
  # compiled only when a target links it.
  set(_wii_remix_had_testing FALSE)
  if(DEFINED BUILD_TESTING)
    set(_wii_remix_had_testing TRUE)
    set(_wii_remix_saved_testing "${BUILD_TESTING}")
  endif()
  set(BUILD_TESTING OFF)
  set(RECOMP_REMIX_API_BUILD_SAMPLE ON CACHE BOOL "" FORCE)
  add_subdirectory("${_wii_remix_api}" shared-remix-api EXCLUDE_FROM_ALL)
  if(_wii_remix_had_testing)
    set(BUILD_TESTING "${_wii_remix_saved_testing}")
  else()
    unset(BUILD_TESTING)
  endif()
endif()

add_library(wii_remix_impl INTERFACE)
if(RECOMP_REMIX_CORE_DIR)
  if(NOT EXISTS "${RECOMP_REMIX_CORE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
      "RECOMP_REMIX_CORE_DIR='${RECOMP_REMIX_CORE_DIR}' does not contain CMakeLists.txt")
  endif()
  if(NOT TARGET recomp-remix-core::core)
    set(RECOMP_REMIX_BUILD_PURPOSE "player" CACHE STRING "Build purpose" FORCE)
    set(RECOMP_REMIX_ENABLE_DEV_TOOLS OFF CACHE BOOL "" FORCE)
    # The core's own tests stay out of this build as well.
    set(_wii_remix_had_testing FALSE)
    if(DEFINED BUILD_TESTING)
      set(_wii_remix_had_testing TRUE)
      set(_wii_remix_saved_testing "${BUILD_TESTING}")
    endif()
    set(BUILD_TESTING OFF)
    add_subdirectory("${RECOMP_REMIX_CORE_DIR}" remix-core EXCLUDE_FROM_ALL)
    if(_wii_remix_had_testing)
      set(BUILD_TESTING "${_wii_remix_saved_testing}")
    else()
      unset(BUILD_TESTING)
    endif()
  endif()
  target_link_libraries(wii_remix_impl INTERFACE recomp-remix-core::core)
  message(STATUS "wiillr: Visual Remix linked: recomp-remix-core (${RECOMP_REMIX_CORE_DIR})")
elseif(WIILLR_REMIX_SAMPLE_CORE)
  target_link_libraries(wii_remix_impl INTERFACE recomp-remix-api::sample_core)
  message(STATUS "wiillr: Visual Remix linked: recomp-remix-api::sample_core")
else()
  target_link_libraries(wii_remix_impl INTERFACE recomp-remix-api::stub)
  message(STATUS "wiillr: Visual Remix linked: recomp-remix-api::stub")
endif()

target_sources(wii_boot PRIVATE src/remix.c src/remix_worker.cpp)
target_compile_definitions(wii_boot PUBLIC WIILLR_VISUAL_REMIX=1)
find_package(Threads REQUIRED)
target_link_libraries(wii_boot PRIVATE Threads::Threads wii_remix_impl)

if(NOT BUILD_TESTING)
  return()
endif()

# The scanout hook in the real wii_gx_tick against a recording core that the
# test defines itself. Its definitions come before the archive's linked core.
add_executable(test_wii_remix_capture tests/test_remix_capture.c)
target_link_libraries(test_wii_remix_capture PRIVATE wii_boot recomp-remix-api::headers)
add_test(NAME wii_remix_scanout_capture COMMAND test_wii_remix_capture "${CMAKE_CURRENT_BINARY_DIR}")

# The adapter alone, compiled against one core for each test.
function(_wii_remix_adapter_test target core kind)
  add_executable(${target} tests/test_remix_adapter.c src/remix.c src/remix_worker.cpp)
  target_include_directories(${target} PRIVATE include
    $<TARGET_PROPERTY:gcn_runtime_core,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_definitions(${target} PRIVATE WIILLR_VISUAL_REMIX=1 WII_REMIX_TEST_CORE=${kind}
    "WII_REMIX_TEST_EXAMPLES=\"${_wii_remix_api}/examples\"")
  target_link_libraries(${target} PRIVATE Threads::Threads ${core})
endfunction()
_wii_remix_adapter_test(test_wii_remix_stub recomp-remix-api::stub 0)
add_test(NAME wii_remix_stub_notice COMMAND test_wii_remix_stub "${CMAKE_CURRENT_BINARY_DIR}")
_wii_remix_adapter_test(test_wii_remix_sample recomp-remix-api::sample_core 1)
add_test(NAME wii_remix_sample_packages COMMAND test_wii_remix_sample "${CMAKE_CURRENT_BINARY_DIR}")
if(RECOMP_REMIX_CORE_DIR)
  _wii_remix_adapter_test(test_wii_remix_core recomp-remix-core::core 2)
  add_test(NAME wii_remix_core_packages COMMAND test_wii_remix_core "${CMAKE_CURRENT_BINARY_DIR}")
endif()

# The whole route through the real mod catalog: package on disk, the player's
# switch, commit, activation. The second build has no adapter and must refuse
# the same enabled package.
if(NOT TARGET recomp-mod-core::core)
  set(BUILD_TESTING OFF)
  add_subdirectory("${WIILLR_MOD_SOURCE_DIR}" shared-mods EXCLUDE_FROM_ALL)
  set(BUILD_TESTING ON)
endif()
foreach(_wii_remix_mods test_wii_remix_mods test_wii_remix_mods_absent)
  add_executable(${_wii_remix_mods} tests/test_remix_mods.cpp native/mod_catalog.cpp)
  target_include_directories(${_wii_remix_mods} PRIVATE include "${WIILLR_UI_SOURCE_DIR}/src"
    $<TARGET_PROPERTY:gcn_runtime_core,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_definitions(${_wii_remix_mods} PRIVATE
    "WII_REMIX_TEST_EXAMPLES=\"${_wii_remix_api}/examples\"")
  target_link_libraries(${_wii_remix_mods} PRIVATE recomp-mod-core::core recomp-persistence-core::core)
endforeach()
target_sources(test_wii_remix_mods PRIVATE src/remix.c src/remix_worker.cpp)
target_compile_definitions(test_wii_remix_mods PRIVATE WIILLR_VISUAL_REMIX=1)
target_link_libraries(test_wii_remix_mods PRIVATE Threads::Threads recomp-remix-api::sample_core)
add_test(NAME wii_remix_mod_catalog COMMAND test_wii_remix_mods "${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME wii_remix_mod_catalog_without_adapter
  COMMAND test_wii_remix_mods_absent "${CMAKE_CURRENT_BINARY_DIR}")
