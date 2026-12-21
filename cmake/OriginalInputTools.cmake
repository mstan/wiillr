# SPDX-License-Identifier: MIT
# Shared by the launcher and the source-only preparation build. No game runtime
# or DSP/graphics provider is needed to read an original system backup.
add_library(wii_aes128 STATIC src/aes128.cpp third_party/tiny-aes-c/aes.c)
target_include_directories(wii_aes128 PUBLIC include PRIVATE third_party/tiny-aes-c)
set_property(SOURCE third_party/tiny-aes-c/aes.c APPEND PROPERTY COMPILE_DEFINITIONS CBC=0 CTR=0 ECB=1)
add_library(wii_menu_welcome STATIC src/menu_welcome.cpp)
set_target_properties(wii_menu_welcome PROPERTIES CXX_STANDARD 23)
target_include_directories(wii_menu_welcome PUBLIC include)
add_library(wii_fs STATIC src/fs.cpp third_party/dolphin-ios-fs/NWC24Identity.cpp third_party/dolphin-ios-fs/FileSystemCommon.cpp
  third_party/dolphin-ios-fs/FS.cpp third_party/dolphin-ios-fs/File.cpp third_party/dolphin-ios-fs/port.cpp)
set_target_properties(wii_fs PROPERTIES CXX_STANDARD 23)
target_include_directories(wii_fs PRIVATE third_party/dolphin-ios-fs PUBLIC include)
target_link_libraries(wii_fs PUBLIC wii_menu_welcome)
add_library(wii_system_backup STATIC native/system_backup.cpp)
target_include_directories(wii_system_backup PUBLIC include)
target_link_libraries(wii_system_backup PUBLIC recomp-persistence-core::core)
add_library(wii_nand_setup STATIC native/nand_setup.cpp)
target_include_directories(wii_nand_setup PUBLIC include)
target_link_libraries(wii_nand_setup PUBLIC wii_aes128 wii_fs)
add_executable(wiillr-nand-setup native/nand_setup_cli.cpp)
target_link_libraries(wiillr-nand-setup PRIVATE wii_nand_setup wii_system_backup)
if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_link_options(wiillr-nand-setup PRIVATE -municode)
endif()

# Wii disc images (plain ISO, CISO, GCZ, WIA, RVZ, WBFS): the pinned
# recomp-image-core Nintendo profile owns containers, keys and decryption.
if(NOT TARGET recomp-image-core::nintendo)
  if(NOT EXISTS "${WIILLR_IMAGE_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "Initialize the pinned recomp-image-core submodule")
  endif()
  set(_wiillr_testing "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory("${WIILLR_IMAGE_SOURCE_DIR}" shared-image EXCLUDE_FROM_ALL)
  set(BUILD_TESTING "${_wiillr_testing}")
  # The core is C++17 (its path code uses the C++17 u8string type); keep it
  # there under this project's C++20 default.
  set_target_properties(recomp_image_nintendo recomp_image_compressed PROPERTIES CXX_STANDARD 17)
endif()
add_library(wii_disc STATIC src/disc.cpp)
target_include_directories(wii_disc PUBLIC include)
target_link_libraries(wii_disc PRIVATE recomp-image-core::nintendo)
add_executable(wiillr-disc-image src/disc_image.cpp)
target_link_libraries(wiillr-disc-image PRIVATE wii_disc recomp-image-core::nintendo)
