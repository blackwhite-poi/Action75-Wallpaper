cmake_minimum_required(VERSION 3.16)
project(Action75FluidPixel LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(ACTION75_SDK_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../../skills/action75-wallpaper-author/sdk" CACHE PATH "Action75Wallpaper.h directory")
set(ACTION75_SDK_VENDOR "${CMAKE_CURRENT_SOURCE_DIR}/../../../vendor-source/windows-native" CACHE PATH "nlohmann/json.hpp directory")

find_program(FXC fxc PATHS "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64" "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x64")
set(GEN "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${GEN}")

add_custom_command(
  OUTPUT "${GEN}/vs_main.h" "${GEN}/ps_sim.h" "${GEN}/ps_display.h"
  COMMAND "${FXC}" /nologo /T vs_5_0 /E VSMain /O3 /Fh "${GEN}/vs_main.h" /Vn g_vs "${CMAKE_CURRENT_SOURCE_DIR}/source/fluid_pixel.hlsl"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSSim /O3 /Fh "${GEN}/ps_sim.h" /Vn g_ps_sim "${CMAKE_CURRENT_SOURCE_DIR}/source/fluid_pixel.hlsl"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSDisplay /O3 /Fh "${GEN}/ps_display.h" /Vn g_ps_display "${CMAKE_CURRENT_SOURCE_DIR}/source/fluid_pixel.hlsl"
  DEPENDS source/fluid_pixel.hlsl
)

add_library(wallpaper SHARED source/wallpaper.cpp source/wallpaper.def "${GEN}/vs_main.h" "${GEN}/ps_sim.h" "${GEN}/ps_display.h")
target_compile_definitions(wallpaper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(wallpaper PRIVATE "${GEN}" "${ACTION75_SDK_INCLUDE}" "${ACTION75_SDK_VENDOR}")
target_link_libraries(wallpaper PRIVATE d3d11 windowscodecs ole32)
set_target_properties(wallpaper PROPERTIES PREFIX "")

add_executable(harness source/harness.cpp)
target_compile_definitions(harness PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(harness PRIVATE "${ACTION75_SDK_INCLUDE}")
target_link_libraries(harness PRIVATE d3d11 windowscodecs ole32)
