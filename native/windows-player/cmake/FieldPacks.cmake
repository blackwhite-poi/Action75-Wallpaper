# Compile the player's opaque variants from the standalone wallpaper sources.
set(field_sources "${ACTION75_ROOT}/examples/native-wallpapers/field-keycap/shaders")
include("${CMAKE_CURRENT_LIST_DIR}/FieldShaders.cmake")

# The shipped DLLs build against the standalone author project and public ABI.
add_subdirectory("${ACTION75_ROOT}/examples/native-wallpapers/field-keycap"
                 "${CMAKE_CURRENT_BINARY_DIR}/field-keycap")
