cmake_minimum_required(VERSION 3.16)
project(Action75SplashCursor LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(ACTION75_SDK_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../../skills/action75-wallpaper-author/sdk" CACHE PATH "Action75Wallpaper.h directory")
set(ACTION75_SDK_VENDOR "${CMAKE_CURRENT_SOURCE_DIR}/../../../vendor-source/windows-native" CACHE PATH "nlohmann/json.hpp directory")

find_program(FXC fxc PATHS "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64" "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x64")
set(GEN "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${GEN}")

set(SHADER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/source/splash_cursor.hlsl")
set(SHADER_HDRS
  "${GEN}/vs_main.h"
  "${GEN}/ps_clear.h"
  "${GEN}/ps_splat.h"
  "${GEN}/ps_burst.h"
  "${GEN}/ps_crown.h"
  "${GEN}/ps_advection.h"
  "${GEN}/ps_divergence.h"
  "${GEN}/ps_curl.h"
  "${GEN}/ps_vorticity.h"
  "${GEN}/ps_pressure.h"
  "${GEN}/ps_gradient.h"
  "${GEN}/ps_prefilter.h"
  "${GEN}/ps_blur.h"
  "${GEN}/ps_display.h"
)

add_custom_command(
  OUTPUT ${SHADER_HDRS}
  COMMAND "${FXC}" /nologo /T vs_5_0 /E VSMain       /O3 /Fh "${GEN}/vs_main.h"       /Vn g_vs_main       "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSClear      /O3 /Fh "${GEN}/ps_clear.h"      /Vn g_ps_clear      "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSSplat      /O3 /Fh "${GEN}/ps_splat.h"      /Vn g_ps_splat      "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSBurst      /O3 /Fh "${GEN}/ps_burst.h"      /Vn g_ps_burst      "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSCrown      /O3 /Fh "${GEN}/ps_crown.h"      /Vn g_ps_crown      "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSAdvection  /O3 /Fh "${GEN}/ps_advection.h"  /Vn g_ps_advection  "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSDivergence /O3 /Fh "${GEN}/ps_divergence.h" /Vn g_ps_divergence "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSCurl       /O3 /Fh "${GEN}/ps_curl.h"       /Vn g_ps_curl       "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSVorticity  /O3 /Fh "${GEN}/ps_vorticity.h"  /Vn g_ps_vorticity  "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSPressure   /O3 /Fh "${GEN}/ps_pressure.h"   /Vn g_ps_pressure   "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSGradient   /O3 /Fh "${GEN}/ps_gradient.h"   /Vn g_ps_gradient   "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSPrefilter  /O3 /Fh "${GEN}/ps_prefilter.h"  /Vn g_ps_prefilter  "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSBlur       /O3 /Fh "${GEN}/ps_blur.h"       /Vn g_ps_blur       "${SHADER_SRC}"
  COMMAND "${FXC}" /nologo /T ps_5_0 /E PSDisplay    /O3 /Fh "${GEN}/ps_display.h"    /Vn g_ps_display    "${SHADER_SRC}"
  DEPENDS "${SHADER_SRC}"
)

add_library(wallpaper SHARED source/wallpaper.cpp source/wallpaper.def ${SHADER_HDRS})
target_compile_definitions(wallpaper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(wallpaper PRIVATE "${GEN}" "${ACTION75_SDK_INCLUDE}" "${ACTION75_SDK_VENDOR}")
target_link_libraries(wallpaper PRIVATE d3d11 windowscodecs ole32)
set_target_properties(wallpaper PROPERTIES PREFIX "")

add_executable(harness source/harness.cpp)
target_compile_definitions(harness PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(harness PRIVATE "${ACTION75_SDK_INCLUDE}")
target_link_libraries(harness PRIVATE d3d11 windowscodecs ole32)
