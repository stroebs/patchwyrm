cmake_minimum_required(VERSION 3.22)
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET 26.5)
endif()
project(patchwyrm VERSION 0.1.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  # Static C++ runtime, so patchwyrm.exe needs no redistributable.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  add_compile_options(/W4 /utf-8 /permissive-)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra)
endif()

add_library(patchwyrm_core INTERFACE)
target_include_directories(patchwyrm_core INTERFACE core/include)

add_executable(patchwyrm bridge/main.cpp)
target_link_libraries(patchwyrm PRIVATE patchwyrm_core)

if(WIN32)
  # The kernel driver itself is built by scripts/build-driver.ps1.
  target_sources(patchwyrm PRIVATE bridge/backend_windows.cpp)
  target_link_libraries(patchwyrm PRIVATE ole32 avrt setupapi newdev)

  # Needs the driver installed, so it is not a CTest test.
  add_executable(windows_loopback tests/windows_loopback.cpp)
  target_link_libraries(windows_loopback PRIVATE patchwyrm_core ole32 setupapi)
elseif(APPLE)
  target_sources(patchwyrm PRIVATE bridge/backend_macos.cpp)
  target_link_libraries(patchwyrm PRIVATE "-framework CoreAudio" "-framework CoreFoundation"
    "-sectcreate __TEXT __info_plist ${CMAKE_SOURCE_DIR}/bridge/Info.plist")

  add_library(PatchwyrmHAL MODULE drivers/macos/PatchwyrmHAL.cpp)
  target_link_libraries(PatchwyrmHAL PRIVATE patchwyrm_core "-framework CoreAudio" "-framework CoreFoundation")
  target_compile_options(PatchwyrmHAL PRIVATE -fvisibility=hidden)
  set_target_properties(PatchwyrmHAL PROPERTIES BUNDLE ON BUNDLE_EXTENSION driver OUTPUT_NAME Patchwyrm
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/drivers/macos/Info.plist)
  # Ad-hoc signature: enough for a local install, not for distribution.
  add_custom_command(TARGET PatchwyrmHAL POST_BUILD
    COMMAND codesign --force --sign - $<TARGET_BUNDLE_DIR:PatchwyrmHAL>)

  # Needs the plug-in installed, so it is not a CTest test.
  add_executable(macos_loopback tests/macos_loopback.cpp)
  target_link_libraries(macos_loopback PRIVATE patchwyrm_core "-framework CoreAudio" "-framework CoreFoundation"
    "-sectcreate __TEXT __info_plist ${CMAKE_SOURCE_DIR}/bridge/Info.plist")
else()
  find_package(Threads REQUIRED)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3>=1.0)
  target_sources(patchwyrm PRIVATE bridge/backend_linux.cpp)
  target_link_libraries(patchwyrm PRIVATE PkgConfig::PIPEWIRE Threads::Threads)
endif()
install(TARGETS patchwyrm RUNTIME DESTINATION bin)

enable_testing()
add_executable(core_tests tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE patchwyrm_core)
foreach(group engine dsp drift_slow drift_none drift_fast)
  add_test(NAME core_${group} COMMAND core_tests ${group})
endforeach()
