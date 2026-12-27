cmake_minimum_required(VERSION 3.16)
project(Action75SplashCursor LANGUAGES CXX)
include(../cursor-common/Cursor.cmake)
add_cursor_wallpaper(splash_cursor.hlsl PSClear PSSplat PSBurst PSCrown PSAdvection
  PSDivergence PSCurl PSVorticity PSPressure PSGradient PSPrefilter PSBlur PSDisplay)
