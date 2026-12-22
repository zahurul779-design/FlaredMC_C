cmake_minimum_required(VERSION 3.22)
project(pojav_overlay CXX)
if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "arm64-v8a only")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(MOD_NAME "Pojav Controls")
set(MOD_AUTHOR "FlaredMC")
set(MOD_VERSION "1.0.0")
set(MOD_LIBRARY_NAME pojav_overlay)
set(MOD_MINECRAFT_VERSIONS [=[["1.21.*","1.26.*","26.*","*"]]=])

include(FetchContent)
# Launcher bundles Preloader built from main. Pin a commit hash once it works.
FetchContent_Declare(preloader_android
  GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git GIT_TAG main)
FetchContent_Declare(json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
FetchContent_MakeAvailable(preloader_android json)

add_library(${MOD_LIBRARY_NAME} SHARED src/MyMod.cpp)
target_link_libraries(${MOD_LIBRARY_NAME} PRIVATE preloader nlohmann_json::nlohmann_json android log dl)

set(PKG ${CMAKE_BINARY_DIR}/package)
configure_file(manifest.json.in ${PKG}/${MOD_LIBRARY_NAME}/manifest.json @ONLY)
add_custom_target(levi_package
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${MOD_LIBRARY_NAME}> ${PKG}/${MOD_LIBRARY_NAME}/
  COMMAND ${CMAKE_COMMAND} -E chdir ${PKG} ${CMAKE_COMMAND} -E tar cf ${CMAKE_BINARY_DIR}/${MOD_LIBRARY_NAME}.levipack --format=zip ${MOD_LIBRARY_NAME}
  DEPENDS ${MOD_LIBRARY_NAME})
