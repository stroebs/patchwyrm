cmake_minimum_required(VERSION 3.22)
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET 26.5)
endif()
project(patchwyrm VERSION 0.2.0 LANGUAGES CXX)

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

# What the command and the control window share.
add_library(patchwyrm_bridge STATIC bridge/find_input.cpp)
target_include_directories(patchwyrm_bridge PUBLIC bridge)
target_link_libraries(patchwyrm_bridge PUBLIC patchwyrm_core)

add_executable(patchwyrm bridge/main.cpp)
target_link_libraries(patchwyrm PRIVATE patchwyrm_bridge)

if(WIN32)
  # The kernel driver itself is built by scripts/build-driver.ps1.
  target_sources(patchwyrm_bridge PRIVATE bridge/backend_windows.cpp)
  target_link_libraries(patchwyrm_bridge PUBLIC ole32 avrt setupapi newdev)

  # Needs the driver installed, so it is not a CTest test.
  add_executable(windows_loopback tests/windows_loopback.cpp)
  target_link_libraries(windows_loopback PRIVATE patchwyrm_core ole32 setupapi)
elseif(APPLE)
  target_sources(patchwyrm_bridge PRIVATE bridge/backend_macos.cpp)
  target_link_libraries(patchwyrm_bridge PUBLIC "-framework CoreAudio" "-framework CoreFoundation"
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
  target_sources(patchwyrm_bridge PRIVATE bridge/backend_linux.cpp)
  target_link_libraries(patchwyrm_bridge PUBLIC PkgConfig::PIPEWIRE Threads::Threads)
endif()
install(TARGETS patchwyrm RUNTIME DESTINATION bin)

option(PATCHWYRM_UI "Build the control window; downloads Dear ImGui and GLFW" ${WIN32})
if(PATCHWYRM_UI)
  include(FetchContent)
  set(GLFW_BUILD_DOCS OFF)
  set(GLFW_INSTALL OFF)
  FetchContent_Declare(glfw
    URL https://github.com/glfw/glfw/releases/download/3.5.1/glfw-3.5.1.zip
    URL_HASH SHA256=ea79bc5feffc254c87291980c2d0bce9acebb68c4983b79f961dcd2cb8a611a0)
  FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.tar.gz
    URL_HASH SHA256=ab054563b427b32d3096a1bd975813d355aaabecfeb537f13cfda9d1dedfe2af)
  FetchContent_MakeAvailable(glfw imgui)
  if(WIN32)
    set(render d3d11)
    set(imgui_backend dx11)
    set(render_libs d3d11 dxgi)
  else()
    find_package(OpenGL REQUIRED)
    set(render gl)
    set(imgui_backend opengl2)
    set(render_libs OpenGL::GL)
  endif()

  add_library(imgui STATIC ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_${imgui_backend}.cpp)
  target_include_directories(imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
  target_link_libraries(imgui PUBLIC glfw ${render_libs})

  add_executable(patchwyrm-ui bridge/ui.cpp bridge/ui_render_${render}.cpp)
  target_link_libraries(patchwyrm-ui PRIVATE patchwyrm_bridge imgui)
  if(MSVC) # no console window
    target_link_options(patchwyrm-ui PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
  endif()
  install(TARGETS patchwyrm-ui RUNTIME DESTINATION bin)
  if(UNIX AND NOT APPLE)
    install(FILES drivers/linux/patchwyrm-ui.desktop DESTINATION share/applications)
  endif()
endif()

enable_testing()
add_executable(core_tests tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE patchwyrm_core)
foreach(group engine dsp drift_slow drift_none drift_fast)
  add_test(NAME core_${group} COMMAND core_tests ${group})
endforeach()
