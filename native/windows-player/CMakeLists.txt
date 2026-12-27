cmake_minimum_required(VERSION 3.24)
set(manager_manifest "${CMAKE_CURRENT_SOURCE_DIR}/../../apps/manager/Cargo.toml")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manager_manifest}")
file(STRINGS "${manager_manifest}" version_line REGEX "^version = " LIMIT_COUNT 1)
string(REGEX MATCH "[0-9]+[.][0-9]+[.][0-9]+" app_version "${version_line}")
project(Action75Native VERSION "${app_version}" LANGUAGES CXX)
if(NOT WIN32)
    message(FATAL_ERROR "Action75Native currently targets Windows")
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
get_filename_component(ACTION75_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(ACTION75_DIST_DIR "${ACTION75_ROOT}/dist" CACHE PATH "Native player output root")
add_library(action75_json INTERFACE)
target_include_directories(action75_json INTERFACE "${ACTION75_ROOT}/vendor-source/windows-native")
add_library(action75_input STATIC src/PlayerConfig.cpp src/RawKeyboard.cpp)
add_library(action75_settings STATIC src/PackSettings.cpp)
add_library(action75_display_guard STATIC src/DisplayGuard.cpp src/MonitorSelection.cpp)
target_include_directories(action75_display_guard PUBLIC include)
target_link_libraries(action75_display_guard PUBLIC user32 dwmapi setupapi advapi32)
target_include_directories(action75_settings PUBLIC include)
target_link_libraries(action75_settings PUBLIC action75_json PRIVATE bcrypt)
set(release_assets "${ACTION75_ROOT}/tools/release-assets.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${release_assets}")
file(READ "${release_assets}" release_inventory)
# Discovery considers both editions, but only scans files actually present.
# A managed author import in the configured library still takes precedence.
set(bundled_ids "")
set(bundled_names "")
foreach(group IN ITEMS wallpapers christmasPacks bundlePacks)
    string(JSON count LENGTH "${release_inventory}" ${group})
    math(EXPR last "${count} - 1")
    foreach(index RANGE ${last})
        if(group STREQUAL "christmasPacks")
            string(JSON id GET "${release_inventory}" ${group} ${index})
        else()
            string(JSON id MEMBER "${release_inventory}" ${group} ${index})
        endif()
        if(NOT id MATCHES "^[A-Za-z0-9_-]+$")
            message(FATAL_ERROR "Invalid wallpaper ID in release-assets.json: ${id}")
        endif()
        string(TOLOWER "${id}" canonical_id)
        if(canonical_id IN_LIST bundled_names)
            if(group STREQUAL "bundlePacks" AND id STREQUAL "stillwater")
                continue()
            endif()
            message(FATAL_ERROR "Duplicate bundled wallpaper ID: ${id}")
        endif()
        list(APPEND bundled_names "${canonical_id}")
        string(APPEND bundled_ids "    \"${id}\",\n")
    endforeach()
endforeach()
list(LENGTH bundled_names bundled_count)
# Keep individual string literals below MSVC's size limit.
string(JSON fingerprints GET "${release_inventory}" bundleFingerprints)
string(REPLACE "\n" ")json\"\nR\"json(" fingerprints "${fingerprints}")
string(JSON christmas_ids GET "${release_inventory}" christmasPacks)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/BundledWallpaperIds.h" CONTENT
    "#pragma once\n#include <array>\n#include <string_view>\ninline constexpr std::array<std::string_view, ${bundled_count}> BundledWallpaperIds = {\n${bundled_ids}};\ninline constexpr char BundleFingerprints[] = R\"json(${fingerprints})json\";\ninline constexpr char ChristmasIds[] = R\"json(${christmas_ids})json\";\n")
add_library(action75_wallpaper_catalog STATIC src/WallpaperCatalog.cpp)
target_include_directories(action75_wallpaper_catalog PUBLIC include PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(action75_wallpaper_catalog PUBLIC action75_settings PRIVATE bcrypt)
target_include_directories(action75_input PUBLIC include)
target_link_libraries(action75_input PUBLIC action75_json user32)
add_executable(Action75GameInput WIN32 src/GameInputMain.cpp)
target_link_libraries(Action75GameInput PRIVATE action75_input wtsapi32 advapi32 shell32)
if(MSVC)
    # The elevated helper is bundled with the per-user application. Resolve
    # static imports from System32 before its entry point sets the runtime policy.
    target_link_options(Action75GameInput PRIVATE /DEPENDENTLOADFLAG:0x800)
endif()
set_target_properties(Action75GameInput PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "$<1:${ACTION75_DIST_DIR}/Action75Native>")
include(cmake/Effekseer.cmake)
include(cmake/Backdrop.cmake)
set(surface_materials "${ACTION75_ROOT}/examples/native-wallpapers/surface-scenes/materials")
function(add_player_surface target scene material)
    set(shader "${surface_materials}/${material}.hlsl")
    set(header "${CMAKE_CURRENT_BINARY_DIR}/${material}Shaders.h")
    add_custom_command(OUTPUT "${header}"
        COMMAND action75_compile_fireworks_shaders "${shader}" "${header}" ${ARGN}
        DEPENDS action75_compile_fireworks_shaders "${shader}" "${surface_materials}/LayerColor.hlsli" VERBATIM)
    add_library(${target} STATIC src/${scene}.cpp "${header}")
    target_include_directories(${target} PUBLIC include PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(${target} PUBLIC action75_json)
endfunction()
add_player_surface(action75_water_surface WaterSurface WaterSurface water)
add_player_surface(action75_glass_shatter GlassShatter GlassShatter glass)
add_player_surface(action75_fireworks FireworksScene Fireworks)
include(cmake/AtlasPacks.cmake)
include(cmake/SurfacePacks.cmake)
include(cmake/FieldPacks.cmake)
set(action75_file_description "Action75 Wallpaper")
set(action75_file_name "Action75Native.exe")
configure_file(cmake/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)
set(action75_file_description "Action75 Game Input")
set(action75_file_name "Action75GameInput.exe")
configure_file(cmake/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/game-input.rc" @ONLY)
target_sources(Action75GameInput PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/game-input.rc")
add_executable(action75_paintball_controls_tests tests/paintball_controls_tests.cpp)
target_link_libraries(action75_paintball_controls_tests PRIVATE action75_settings action75_effekseer_backend d3d11 d3dcompiler dxgi ole32)
add_executable(action75_prepare_legacy_paintball EXCLUDE_FROM_ALL tests/PrepareLegacyPaintball.cpp)
target_include_directories(action75_prepare_legacy_paintball PRIVATE
    "${ACTION75_EFFEKSEER_ROOT}/src/EffekseerMaterialCompiler")
target_link_libraries(action75_prepare_legacy_paintball PRIVATE EffekseerRendererDX11)
set(paintball_artwork "${ACTION75_ROOT}/wallpapers-native/paintball-native")
set(paintball_abi1_fixture "${CMAKE_CURRENT_BINARY_DIR}/test-data/paintball-abi1")
file(GLOB paintball_test_effects CONFIGURE_DEPENDS "${paintball_artwork}/*.efk")
file(GLOB paintball_test_materials CONFIGURE_DEPENDS "${paintball_artwork}/materials/*.efkmat")
file(GLOB_RECURSE paintball_test_resources CONFIGURE_DEPENDS
    "${paintball_artwork}/textures/*")
set(paintball_ready "${paintball_abi1_fixture}/ready")
# Compile legacy caches in the test tree and leave the ABI2 release cache intact.
add_custom_command(OUTPUT "${paintball_ready}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${paintball_abi1_fixture}/materials"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${paintball_artwork}/settings.json" ${paintball_test_effects} "${paintball_abi1_fixture}"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${paintball_artwork}/textures" "${paintball_abi1_fixture}/textures"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        ${paintball_test_materials} "${paintball_abi1_fixture}/materials"
    COMMAND action75_prepare_legacy_paintball "${paintball_artwork}" "${paintball_abi1_fixture}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${paintball_ready}"
    DEPENDS action75_prepare_legacy_paintball "${paintball_artwork}/settings.json"
            ${paintball_test_effects} ${paintball_test_materials} ${paintball_test_resources}
    VERBATIM)
add_custom_target(action75_legacy_paintball_fixture DEPENDS "${paintball_ready}")
add_dependencies(action75_paintball_controls_tests action75_legacy_paintball_fixture)
add_test(NAME native_paintball_controls COMMAND action75_paintball_controls_tests "${paintball_abi1_fixture}")
# This registry is a reviewed build input, independent of the historical
# catalog fingerprints (which permit per-file migration alternatives).
set(official_registry_file "${ACTION75_ROOT}/tools/official-wallpaper-trust.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${official_registry_file}")
file(READ "${official_registry_file}" official_registry)
# MSVC limits individual string literals, concatenate reviewed JSON lines.
string(REPLACE "\n" ")official\"\nR\"official(" official_registry "${official_registry}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/OfficialWallpaperRegistry.h" CONTENT
    "#pragma once\ninline constexpr char OfficialWallpaperRegistry[] = R\"official(${official_registry})official\";\n")
add_library(action75_wallpaper_trust STATIC src/WallpaperTrust.cpp src/ExternalExecutionPolicy.cpp src/WallpaperExecutionPolicy.cpp)
target_include_directories(action75_wallpaper_trust PUBLIC include PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(action75_wallpaper_trust PUBLIC action75_json bcrypt crypt32 ole32)

add_library(action75_host_output STATIC src/Dx12Output.cpp)
target_link_libraries(action75_host_output PUBLIC action75_pack_backdrop d3d12 dcomp)
add_library(action75_native_plugin STATIC src/NativePluginSession.cpp)
target_include_directories(action75_native_plugin PUBLIC include)
target_link_libraries(action75_native_plugin PUBLIC action75_wallpaper_trust action75_host_output d3d11 dxgi advapi32 userenv user32 ole32)
option(ACTION75_WORKER_HANG_DIAGNOSTICS "Capture local wallpaper worker minidumps on timeout" OFF)
if(ACTION75_WORKER_HANG_DIAGNOSTICS)
    target_compile_definitions(action75_native_plugin PUBLIC ACTION75_WORKER_HANG_DIAGNOSTICS)
endif()
add_executable(Action75WallpaperWorker WIN32 src/NativePluginWorker.cpp src/NativePluginWorker12.cpp cmake/ProcessHeap.manifest)
target_include_directories(Action75WallpaperWorker PRIVATE include)
target_link_libraries(Action75WallpaperWorker PRIVATE action75_wallpaper_trust action75_json d3d11 d3d12 dxgi advapi32 shell32 ole32)
if(MSVC)
    target_link_libraries(Action75WallpaperWorker PRIVATE delayimp)
    # Resolve static imports before wWinMain from System32 only, even for an
    # ordinary worker. Pack-local code is loaded later by exact path.
    target_link_options(Action75WallpaperWorker PRIVATE /DEPENDENTLOADFLAG:0x800 /DELAYLOAD:d3d12.dll /DELAYLOAD:d3d11.dll)
endif()
set_target_properties(Action75WallpaperWorker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<1:${ACTION75_DIST_DIR}/Action75Native>")
add_library(action75_data_descriptor STATIC src/BuiltInDataDescriptor.cpp)
target_include_directories(action75_data_descriptor PUBLIC include)
target_link_libraries(action75_data_descriptor PUBLIC action75_json)
add_library(action75_compiled_data_scene STATIC src/BuiltInDataScene.cpp
    src/SpriteBurst.cpp src/KeycapEffect.cpp src/FieldEffect.cpp src/ProceduralBurst.cpp src/PixelFluid.cpp)
target_include_directories(action75_compiled_data_scene PUBLIC include)
target_link_libraries(action75_compiled_data_scene PUBLIC action75_json
    action75_settings action75_pack_backdrop action75_effekseer_backend
    action75_water_surface action75_fireworks action75_glass_shatter
    d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_executable(Action75DataWorker WIN32 src/BuiltInDataWorker.cpp cmake/ProcessHeap.manifest)
target_include_directories(Action75DataWorker PRIVATE include)
target_link_libraries(Action75DataWorker PRIVATE action75_compiled_data_scene advapi32 shell32 ole32)
if(MSVC)
    target_link_libraries(Action75DataWorker PRIVATE delayimp)
    target_link_options(Action75DataWorker PRIVATE /DEPENDENTLOADFLAG:0x800
        /DELAYLOAD:mfplat.dll /DELAYLOAD:d3dcompiler_47.dll)
endif()
set_target_properties(Action75DataWorker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<1:${ACTION75_DIST_DIR}/Action75Native>")
foreach(host Action75Native Action75Perf)
    add_executable(${host} WIN32 cmake/ProcessHeap.manifest
        src/main.cpp src/WindowPresenter.cpp src/IpcServer.cpp src/InputRelay.cpp src/KeyboardTaskbar.cpp)
    target_include_directories(${host} PRIVATE include)
    target_compile_definitions(${host} PRIVATE ACTION75_PLAYER_VERSION="${PROJECT_VERSION}")
    target_link_libraries(${host} PRIVATE action75_pack_backdrop
        action75_input action75_settings action75_wallpaper_catalog action75_display_guard
        action75_native_plugin action75_data_descriptor d3d11 d3d12 dcomp dxgi d3dcompiler windowscodecs ole32 shell32 psapi advapi32
        mfplat mfuuid mf oleaut32 shlwapi)
    if(MSVC)
        target_link_libraries(${host} PRIVATE delayimp)
        target_link_options(${host} PRIVATE /DELAYLOAD:d3d11.dll /DELAYLOAD:d3d12.dll /DELAYLOAD:dcomp.dll
            /DELAYLOAD:mfplat.dll /DELAYLOAD:d3dcompiler_47.dll)
    endif()
    set_target_properties(${host} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<1:${ACTION75_DIST_DIR}/${host}>")
    add_dependencies(${host} Action75WallpaperWorker Action75DataWorker)
    target_sources(${host} PRIVATE src/TrayMenu.cpp)
    target_link_libraries(${host} PRIVATE shcore gdi32 uxtheme dwmapi wtsapi32 bcrypt)
endforeach()
add_dependencies(Action75Native Action75GameInput)
target_sources(Action75Native PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/app.rc")
function(stage_action75_worker host)
    add_custom_target(${host}_stage_worker
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${host}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:Action75WallpaperWorker>"
            "$<TARGET_FILE_DIR:${host}>/Action75WallpaperWorker.exe"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Action75DataWorker>" "$<TARGET_FILE_DIR:${host}>/Action75DataWorker.exe"
        DEPENDS Action75WallpaperWorker Action75DataWorker VERBATIM)
    add_dependencies(${host} ${host}_stage_worker)
endfunction()
stage_action75_worker(Action75Perf)
add_executable(action75_native_core_tests tests/core_tests.cpp)
target_link_libraries(action75_native_core_tests PRIVATE action75_input action75_display_guard)
foreach(target Action75Native action75_input action75_settings action75_display_guard action75_water_surface action75_fireworks action75_glass_shatter action75_native_core_tests)
    target_compile_options(${target} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endforeach()
enable_testing()
add_executable(action75_wallpaper_trust_tests tests/WallpaperTrustTests.cpp)
target_link_libraries(action75_wallpaper_trust_tests PRIVATE action75_wallpaper_trust)
add_test(NAME native_wallpaper_trust COMMAND action75_wallpaper_trust_tests "${ACTION75_ROOT}/wallpapers-native")
add_executable(action75_input_queue_tests tests/InputQueueTests.cpp)
target_link_libraries(action75_input_queue_tests PRIVATE action75_native_plugin)
add_test(NAME native_input_queue_reset COMMAND action75_input_queue_tests)
add_executable(action75_input_relay_tests tests/InputRelayTests.cpp src/InputRelay.cpp)
target_include_directories(action75_input_relay_tests PRIVATE include)
target_link_libraries(action75_input_relay_tests PRIVATE bcrypt ole32 advapi32 shell32)
target_compile_options(action75_input_relay_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
add_executable(action75_frame_commit_tests tests/frame_commit_tests.cpp)
target_include_directories(action75_frame_commit_tests PRIVATE include)
add_test(NAME native_frame_commit COMMAND action75_frame_commit_tests)
add_executable(action75_expired_requests_tests tests/expired_requests_tests.cpp)
target_include_directories(action75_expired_requests_tests PRIVATE include)
add_test(NAME native_expired_requests COMMAND action75_expired_requests_tests)
add_executable(action75_recent_input_edges_tests tests/recent_input_edges_tests.cpp)
target_include_directories(action75_recent_input_edges_tests PRIVATE include)
add_test(NAME native_recent_input_edge_parity COMMAND action75_recent_input_edges_tests)
set_target_properties(action75_input_relay_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY
    "$<1:${CMAKE_CURRENT_BINARY_DIR}/relay-tests>")
add_dependencies(action75_input_relay_tests Action75GameInput)
add_custom_command(TARGET action75_input_relay_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:Action75GameInput>"
        "$<TARGET_FILE_DIR:action75_input_relay_tests>/Action75GameInput.exe" VERBATIM)
add_test(NAME native_input_relay_lifecycle COMMAND action75_input_relay_tests)
add_executable(action75_settings_patch_merge_tests tests/settings_patch_merge_tests.cpp)
target_include_directories(action75_settings_patch_merge_tests PRIVATE src)
target_link_libraries(action75_settings_patch_merge_tests PRIVATE action75_json)
add_test(NAME native_settings_patch_merge_parity COMMAND action75_settings_patch_merge_tests)
add_executable(action75_optional_graphics_tests tests/optional_graphics.cpp)
target_include_directories(action75_optional_graphics_tests PRIVATE src)
add_test(NAME native_optional_graphics COMMAND action75_optional_graphics_tests)
if(MSVC)
    add_test(NAME native_optional_imports COMMAND python -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/optional_imports.py" "${CMAKE_LINKER}"
        "$<TARGET_FILE:Action75Native>" "$<TARGET_FILE:Action75DataWorker>")
endif()
add_test(NAME native_player_settings_recovery COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/player_settings_recovery.py" "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}")
set_tests_properties(native_player_settings_recovery PROPERTIES TIMEOUT 60)
add_test(NAME native_playback_properties COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/player_properties.py" "$<TARGET_FILE:Action75Native>")
set_tests_properties(native_playback_properties PROPERTIES TIMEOUT 90)
add_library(action75_worker_test_wallpaper MODULE tests/WorkerTestWallpaper.cpp)
target_include_directories(action75_worker_test_wallpaper PRIVATE include)
target_link_libraries(action75_worker_test_wallpaper PRIVATE advapi32)
set_target_properties(action75_worker_test_wallpaper PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-wallpaper")
add_executable(action75_native_plugin_tests tests/NativePluginSessionTests.cpp)
target_link_libraries(action75_native_plugin_tests PRIVATE action75_native_plugin)
add_dependencies(action75_native_plugin_tests Action75WallpaperWorker action75_worker_test_wallpaper)
stage_action75_worker(action75_native_plugin_tests)
add_test(NAME native_appcontainer_plugin COMMAND action75_native_plugin_tests "$<TARGET_FILE:action75_worker_test_wallpaper>")
add_test(NAME native_worker_cleanup COMMAND action75_native_plugin_tests --cleanup-only)
# Real ordinary/sandbox worker routes on WARP, with reviewed release bytes.
add_executable(action75_official_runtime_tests tests/OfficialRuntimeTests.cpp)
target_link_libraries(action75_official_runtime_tests PRIVATE action75_native_plugin d3d12)
set_target_properties(action75_official_runtime_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY
    "$<1:${CMAKE_CURRENT_BINARY_DIR}/official-runtime-tests>")
stage_action75_worker(action75_official_runtime_tests)
add_test(NAME native_official_execution_routes COMMAND action75_official_runtime_tests
    "${ACTION75_ROOT}/wallpapers-native/afterimage")
set_tests_properties(native_official_execution_routes PROPERTIES TIMEOUT 60)
add_test(NAME native_execution_policy_wire COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/official_execution_policy.py"
    "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}")
set_tests_properties(native_execution_policy_wire PROPERTIES TIMEOUT 90)
# Only these tests replace the Windows profile creator at link time.
add_library(action75_failing_session STATIC src/NativePluginSession.cpp)
target_include_directories(action75_failing_session PUBLIC include)
target_compile_definitions(action75_failing_session PUBLIC _USERENV_ CreateAppContainerProfile=TestCreateAppContainerProfile)
target_link_libraries(action75_failing_session PUBLIC action75_wallpaper_trust action75_host_output d3d11 dxgi advapi32 userenv user32 ole32)
add_executable(action75_native_fallback_tests tests/NativePluginSessionFallbackTests.cpp)
target_link_libraries(action75_native_fallback_tests PRIVATE action75_failing_session)
add_test(NAME native_appcontainer_fallback COMMAND action75_native_fallback_tests)
# A test-only worker replaces D3D12CreateDevice at link time; no fault hook is
# present in the distributed executable. Its own directory prevents staging
# the test image into other executable or package outputs.
add_executable(action75_route_fault_worker WIN32 src/NativePluginWorker.cpp
    src/NativePluginWorker12.cpp tests/WorkerDeviceFault.cpp cmake/ProcessHeap.manifest)
target_include_directories(action75_route_fault_worker PRIVATE include)
target_compile_definitions(action75_route_fault_worker PRIVATE D3D12CreateDevice=TestD3D12CreateDevice)
target_link_libraries(action75_route_fault_worker PRIVATE action75_wallpaper_trust action75_json d3d11 d3d12 dxgi advapi32 shell32 ole32)
set_target_properties(action75_route_fault_worker PROPERTIES OUTPUT_NAME Action75WallpaperWorker
    RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_CURRENT_BINARY_DIR}/route-tests>")
add_executable(action75_native_route_tests tests/NativePluginRouteTests.cpp)
target_link_libraries(action75_native_route_tests PRIVATE action75_native_plugin dcomp d3d12)
set_target_properties(action75_native_route_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_CURRENT_BINARY_DIR}/route-tests>")
add_dependencies(action75_native_route_tests action75_route_fault_worker action75_worker_test_wallpaper)
add_test(NAME native_worker_route_failures COMMAND action75_native_route_tests "$<TARGET_FILE:action75_worker_test_wallpaper>")
set_tests_properties(native_worker_route_failures PROPERTIES TIMEOUT 30)
add_test(NAME native_hardware_alpha COMMAND action75_native_route_tests
    "$<TARGET_FILE:action75_worker_test_wallpaper>" --hardware-alpha)
set_tests_properties(native_hardware_alpha PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
# Reuse the actual player's compiled IPC and selection paths. The failing
# executable stays in the test build directory, outside the distribution.
add_executable(action75_fallback_player WIN32 cmake/ProcessHeap.manifest
    tests/FailAppContainerProfile.cpp $<TARGET_OBJECTS:Action75Native>)
get_target_property(player_libraries Action75Native LINK_LIBRARIES)
list(REMOVE_ITEM player_libraries action75_native_plugin)
target_link_libraries(action75_fallback_player PRIVATE action75_failing_session ${player_libraries})
target_link_options(action75_fallback_player PRIVATE "$<TARGET_PROPERTY:Action75Native,LINK_OPTIONS>")
add_dependencies(action75_fallback_player action75_worker_test_wallpaper)
set_target_properties(action75_fallback_player PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_CURRENT_BINARY_DIR}/fallback-tests>")
stage_action75_worker(action75_fallback_player)
add_test(NAME native_appcontainer_selection COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:action75_fallback_player>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hardware --profile-failure)
set_tests_properties(native_appcontainer_selection PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
add_test(NAME native_first_frame_failure_route COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:action75_fallback_player>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hardware --first-frame-failure)
set_tests_properties(native_first_frame_failure_route PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
add_executable(action75_wallpaper_catalog_tests tests/wallpaper_catalog_tests.cpp src/SpriteBurst.cpp)
target_link_libraries(action75_wallpaper_catalog_tests PRIVATE action75_wallpaper_catalog d3d11 d3dcompiler windowscodecs ole32)
add_test(NAME native_wallpaper_catalog COMMAND action75_wallpaper_catalog_tests)
add_executable(action75_wallpaper_execution_policy_tests tests/WallpaperExecutionPolicyTests.cpp src/SpriteBurst.cpp)
target_link_libraries(action75_wallpaper_execution_policy_tests PRIVATE action75_wallpaper_trust action75_wallpaper_catalog d3d11 d3dcompiler windowscodecs ole32)
add_test(NAME native_wallpaper_execution_policy COMMAND action75_wallpaper_execution_policy_tests "${ACTION75_ROOT}/wallpapers-native")
add_executable(action75_builtin_data_pins_tests tests/BuiltInDataPinsTests.cpp)
target_include_directories(action75_builtin_data_pins_tests PRIVATE include src)
target_link_libraries(action75_builtin_data_pins_tests PRIVATE ole32)
add_test(NAME native_builtin_data_pins COMMAND action75_builtin_data_pins_tests)
add_executable(action75_pixel_fluid_tests tests/pixel_fluid_tests.cpp src/PixelFluid.cpp)
target_include_directories(action75_pixel_fluid_tests PRIVATE include)
target_compile_options(action75_pixel_fluid_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>)
add_test(NAME native_pixel_fluid_physics COMMAND action75_pixel_fluid_tests)
add_executable(action75_procedural_fluid_upload_tests tests/procedural_fluid_upload_tests.cpp src/PixelFluid.cpp)
target_include_directories(action75_procedural_fluid_upload_tests PRIVATE include)
add_test(NAME native_procedural_fluid_upload COMMAND action75_procedural_fluid_upload_tests)
add_executable(action75_procedural_probe tests/ProceduralProbe.cpp src/ProceduralBurst.cpp src/PixelFluid.cpp src/SpriteBurst.cpp)
target_include_directories(action75_procedural_probe PRIVATE include)
target_link_libraries(action75_procedural_probe PRIVATE action75_pack_backdrop action75_settings action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_executable(action75_snow_probe tests/SnowCrystalProbe.cpp src/FieldEffect.cpp)
target_include_directories(action75_snow_probe PRIVATE include)
target_link_libraries(action75_snow_probe PRIVATE action75_pack_backdrop action75_settings action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_executable(action75_field_arc_targets_tests tests/field_arc_targets_tests.cpp)
target_include_directories(action75_field_arc_targets_tests PRIVATE include)
target_link_libraries(action75_field_arc_targets_tests PRIVATE action75_json)
add_test(NAME native_field_arc_targets COMMAND action75_field_arc_targets_tests "${ACTION75_ROOT}/wallpapers-native/keycap-glow/layout.json")
add_executable(action75_field_probe tests/FieldProbe.cpp src/FieldEffect.cpp)
target_include_directories(action75_field_probe PRIVATE include)
target_link_libraries(action75_field_probe PRIVATE action75_pack_backdrop action75_settings action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_executable(action75_keycap_probe tests/KeycapProbe.cpp src/KeycapEffect.cpp)
target_include_directories(action75_keycap_probe PRIVATE include)
target_link_libraries(action75_keycap_probe PRIVATE action75_pack_backdrop action75_settings action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_executable(action75_display_guard_tests tests/display_guard_policy_tests.cpp)
target_include_directories(action75_display_guard_tests PRIVATE include)
add_test(NAME native_display_guard_policy COMMAND action75_display_guard_tests)
add_executable(action75_pack_settings_tests tests/pack_settings_tests.cpp)
target_link_libraries(action75_pack_settings_tests PRIVATE action75_settings)
add_test(NAME native_pack_settings COMMAND action75_pack_settings_tests)
add_test(NAME native_mapping_input COMMAND action75_native_core_tests "${ACTION75_ROOT}")
add_executable(action75_effekseer_probe tests/effekseer-probe/BackendProbe.cpp)
target_link_libraries(action75_effekseer_probe PRIVATE action75_pack_backdrop action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_effect_pixel_mapping COMMAND action75_effekseer_probe "${ACTION75_EFFEKSEER_DIAGNOSTIC_RESOURCES}/square_r.efkefc")
add_subdirectory(tests/video-probe)


add_executable(action75_sprite_state_tests tests/sprite_state_tests.cpp)
target_include_directories(action75_sprite_state_tests PRIVATE include)
add_test(NAME native_sprite_state COMMAND action75_sprite_state_tests)
add_executable(action75_sprite_burst_probe tests/SpriteBurstProbe.cpp
    src/SpriteBurst.cpp)
target_include_directories(action75_sprite_burst_probe PRIVATE include)
target_link_libraries(action75_sprite_burst_probe PRIVATE action75_pack_backdrop action75_effekseer_backend
    d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_sprite_burst_pixels COMMAND action75_sprite_burst_probe
    "${ACTION75_ROOT}/wallpapers-native/afterimage/background.png"
    "${ACTION75_ROOT}/wallpapers-native/afterimage/burst.png")
add_test(NAME native_sprite_multiply_pixels COMMAND action75_sprite_burst_probe
    "${ACTION75_ROOT}/wallpapers-native/folio/background.png"
    "${ACTION75_ROOT}/wallpapers-native/folio/burst.png" --multiply)
add_test(NAME native_opaque_backdrop_copy COMMAND action75_sprite_burst_probe
    "${ACTION75_ROOT}/wallpapers-native/afterimage/background.png" --backdrop)

add_executable(action75_frame_pacer_tests tests/pacer_workload.cpp)
target_include_directories(action75_frame_pacer_tests PRIVATE include)
add_test(NAME native_frame_pacer_workload COMMAND action75_frame_pacer_tests)
add_executable(action75_input_lookup_tests tests/input_lookup_tests.cpp)
target_link_libraries(action75_input_lookup_tests PRIVATE action75_input)
add_test(NAME native_input_lookup_parity COMMAND action75_input_lookup_tests "${ACTION75_ROOT}")
add_executable(action75_latest_preview_frame_tests tests/latest_preview_frame_tests.cpp)
target_include_directories(action75_latest_preview_frame_tests PRIVATE include)
add_test(NAME native_latest_preview_frame COMMAND action75_latest_preview_frame_tests)
add_executable(action75_live_frames_tests tests/live_frames_tests.cpp)
target_include_directories(action75_live_frames_tests PRIVATE include)
target_link_libraries(action75_live_frames_tests PRIVATE ole32)
add_test(NAME native_live_frames COMMAND action75_live_frames_tests)
set_tests_properties(native_live_frames PROPERTIES TIMEOUT 15)
add_executable(action75_shared_preview_tests tests/shared_preview_tests.cpp src/NativePluginWorker12.cpp)
target_include_directories(action75_shared_preview_tests PRIVATE include src)
target_link_libraries(action75_shared_preview_tests PRIVATE d3d12 dxgi)
add_test(NAME native_shared_preview COMMAND action75_shared_preview_tests)
set_tests_properties(native_shared_preview PROPERTIES TIMEOUT 20)
add_executable(action75_preview_pipe_writer_tests tests/preview_pipe_writer_tests.cpp)
target_include_directories(action75_preview_pipe_writer_tests PRIVATE include)
add_test(NAME native_preview_pipe_writer COMMAND action75_preview_pipe_writer_tests)
set_tests_properties(native_preview_pipe_writer PROPERTIES TIMEOUT 20)
add_executable(action75_frame_latency_tests tests/frame_latency_tests.cpp)
target_include_directories(action75_frame_latency_tests PRIVATE include)
add_test(NAME native_frame_latency_recovery COMMAND action75_frame_latency_tests)
add_test(NAME native_atlas_backend_parity COMMAND action75_sprite_burst_probe
    "${ACTION75_ROOT}/wallpapers-native/afterimage/background.png"
    "${ACTION75_ROOT}/wallpapers-native/afterimage/burst.png" --atlas-parity)
set_tests_properties(native_atlas_backend_parity PROPERTIES SKIP_RETURN_CODE 77)

add_executable(action75_background_appearance_tests tests/background_appearance_tests.cpp
    src/SpriteBurst.cpp)
target_include_directories(action75_background_appearance_tests PRIVATE include)
target_link_libraries(action75_background_appearance_tests PRIVATE action75_pack_backdrop action75_effekseer_backend
    d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_background_appearance_pixels COMMAND action75_background_appearance_tests)

set(black_hole_src "${ACTION75_ROOT}/examples/native-wallpapers/black-hole/src")
include("${black_hole_src}/../cmake/BlackHoleShaders.cmake")
add_executable(action75_black_hole_scene_tests tests/black_hole_scene_tests.cpp "${black_hole_src}/BlackHoleScene.cpp")
action75_black_hole_shaders(action75_black_hole_scene_tests)
target_include_directories(action75_black_hole_scene_tests PRIVATE "${black_hole_src}" include
    "${ACTION75_ROOT}/vendor-source/windows-native/nlohmann" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(action75_black_hole_scene_tests PRIVATE action75_pack_backdrop
    action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_black_hole_scene COMMAND action75_black_hole_scene_tests
    "${ACTION75_ROOT}/wallpapers-native/black-hole")

add_executable(action75_fireworks_scene_tests tests/fireworks_scene_tests.cpp)
target_link_libraries(action75_fireworks_scene_tests PRIVATE action75_pack_backdrop action75_fireworks action75_settings
    action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_fireworks_scene COMMAND action75_fireworks_scene_tests
    "${ACTION75_ROOT}/wallpapers-native/night-fireworks")

add_executable(action75_water_surface_tests tests/water_surface_tests.cpp)
target_link_libraries(action75_water_surface_tests PRIVATE action75_pack_backdrop action75_water_surface action75_settings
    action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_water_surface COMMAND action75_water_surface_tests
    "${ACTION75_ROOT}/wallpapers-native/stillwater")

add_executable(action75_glass_shatter_tests tests/glass_shatter_tests.cpp)
target_link_libraries(action75_glass_shatter_tests PRIVATE action75_pack_backdrop action75_glass_shatter action75_settings
    action75_effekseer_backend d3d11 dxgi d3dcompiler windowscodecs ole32 mfplat mfuuid mf oleaut32 shlwapi)
add_test(NAME native_glass_shatter COMMAND action75_glass_shatter_tests
    "${ACTION75_ROOT}/wallpapers-native/glass-shatter")

add_executable(action75_diagnostics_tests tests/diagnostics_tests.cpp)
target_include_directories(action75_diagnostics_tests PRIVATE include)
target_link_libraries(action75_diagnostics_tests PRIVATE action75_json)
add_test(NAME native_diagnostics_retention COMMAND action75_diagnostics_tests)
add_executable(action75_surface_pack_parity tests/SurfacePackParity.cpp)
target_link_libraries(action75_surface_pack_parity PRIVATE action75_settings action75_water_surface action75_fireworks d3d11)
add_test(NAME native_surface_pack_parity COMMAND action75_surface_pack_parity "${ACTION75_ROOT}/tools/fixtures/builtins-abi1")

foreach(target Action75Native Action75Perf action75_compiled_data_scene action75_snow_probe action75_field_probe action75_keycap_probe)
    action75_use_field_shaders(${target})
endforeach()

add_test(NAME native_monitor_reconnect COMMAND python
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/monitor_reconnect.py" "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}")
set_tests_properties(native_monitor_reconnect PROPERTIES TIMEOUT 45)
add_test(NAME native_monitor_identity_change COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/monitor_reconnect.py" "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}"
    --identity-fixture "$<TARGET_FILE:action75_worker_test_wallpaper>")
set_tests_properties(native_monitor_identity_change PROPERTIES TIMEOUT 30)
add_test(NAME native_large_catalog COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/large_catalog.py" "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}")
set_tests_properties(native_large_catalog PROPERTIES TIMEOUT 45)
add_test(NAME native_preview_stream COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/preview_stream.py" "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}")
set_tests_properties(native_preview_stream PROPERTIES TIMEOUT 60)

add_executable(action75_dx12_window_tests tests/Dx12WindowTest.cpp)
target_link_libraries(action75_dx12_window_tests PRIVATE action75_host_output)
add_test(NAME native_dx12_window COMMAND action75_dx12_window_tests)
set_tests_properties(native_dx12_window PROPERTIES TIMEOUT 20)
add_test(NAME native_dx12_fence_poll COMMAND action75_dx12_window_tests --fence-only)
set_tests_properties(native_dx12_fence_poll PROPERTIES TIMEOUT 15)
add_test(NAME native_dx12_reconnect COMMAND python
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/monitor_reconnect.py" "$<TARGET_FILE:Action75Native>" "${ACTION75_ROOT}" --dx12)
set_tests_properties(native_dx12_reconnect PROPERTIES TIMEOUT 45)
add_test(NAME native_wallpaper_recovery COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}")
set_tests_properties(native_wallpaper_recovery PROPERTIES TIMEOUT 80)
add_test(NAME native_basic_feedback COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/basic_feedback.py" "$<TARGET_FILE:Action75Native>"
    "${ACTION75_ROOT}" "$<TARGET_FILE:action75_worker_test_wallpaper>")
set_tests_properties(native_basic_feedback PROPERTIES TIMEOUT 35)
add_test(NAME native_wallpaper_receipts COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --receipt-only)
set_tests_properties(native_wallpaper_receipts PROPERTIES TIMEOUT 30)
add_test(NAME native_command_dispatch_timeout COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --dispatch-timeout)
set_tests_properties(native_command_dispatch_timeout PROPERTIES TIMEOUT 30)
add_test(NAME native_selection_submission COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hardware --submission)
set_tests_properties(native_selection_submission PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
add_test(NAME native_presentation_timeout COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hardware --presentation-timeout)
set_tests_properties(native_presentation_timeout PROPERTIES TIMEOUT 50 SKIP_RETURN_CODE 77)
add_test(NAME native_submission_revisions COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hardware --submission-revisions)
set_tests_properties(native_submission_revisions PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
add_test(NAME native_wallpaper_slow_input COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --slow-event-only)
set_tests_properties(native_wallpaper_slow_input PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_shared_render COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --shared-render-only)
set_tests_properties(native_wallpaper_shared_render PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_dx11_render COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --dx11-render-only)
set_tests_properties(native_wallpaper_dx11_render PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_safe_hit_test COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hit-test-only)
set_tests_properties(native_wallpaper_safe_hit_test PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_settings_ticket COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --settings-ticket)
set_tests_properties(native_wallpaper_settings_ticket PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_settings_ticket_negatives COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --settings-ticket-negatives)
set_tests_properties(native_wallpaper_settings_ticket_negatives PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_settings_ticket_recovery COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --settings-ticket-recovery)
set_tests_properties(native_wallpaper_settings_ticket_recovery PROPERTIES TIMEOUT 30)
add_test(NAME native_wallpaper_event_order COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --hardware --order-only)
set_tests_properties(native_wallpaper_event_order PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
add_test(NAME native_wallpaper_revisions COMMAND python -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/wallpaper_recovery.py" "$<TARGET_FILE:Action75Native>"
    "$<TARGET_FILE:action75_worker_test_wallpaper>" "${ACTION75_ROOT}" --versions)
set_tests_properties(native_wallpaper_revisions PROPERTIES TIMEOUT 90)

add_executable(action75_desktop_shell_fixture tests/DesktopShellFixture.cpp)
target_link_libraries(action75_desktop_shell_fixture PRIVATE user32)
add_test(NAME native_desktop_layer COMMAND python "${CMAKE_CURRENT_SOURCE_DIR}/tests/desktop_layer.py"
    "$<TARGET_FILE:Action75Native>" "$<TARGET_FILE:action75_desktop_shell_fixture>" "${ACTION75_ROOT}")
set_tests_properties(native_desktop_layer PROPERTIES TIMEOUT 150)

add_executable(action75_builtin_reuse_protocol_tests tests/BuiltinReuseProtocolTests.cpp)
target_include_directories(action75_builtin_reuse_protocol_tests PRIVATE src)
# Keep assertions enabled in Release: this small test has no external fixture.
if(MSVC)
    target_compile_options(action75_builtin_reuse_protocol_tests PRIVATE /UNDEBUG)
endif()
add_test(NAME native_builtin_reuse_protocol COMMAND action75_builtin_reuse_protocol_tests)
add_executable(action75_builtin_reuse_endpoint_tests tests/BuiltinReuseEndpointTests.cpp)
target_include_directories(action75_builtin_reuse_endpoint_tests PRIVATE src include)
if(MSVC)
    target_compile_options(action75_builtin_reuse_endpoint_tests PRIVATE /UNDEBUG)
endif()
add_test(NAME native_builtin_reuse_endpoint COMMAND action75_builtin_reuse_endpoint_tests)
add_executable(action75_builtin_scene_channel_tests tests/BuiltinSceneChannelTests.cpp)
target_include_directories(action75_builtin_scene_channel_tests PRIVATE src include)
if(MSVC)
    target_compile_options(action75_builtin_scene_channel_tests PRIVATE /UNDEBUG)
endif()
add_test(NAME native_builtin_scene_channels COMMAND action75_builtin_scene_channel_tests)
add_executable(action75_builtin_reuse_runtime_tests tests/BuiltinReuseRuntimeTests.cpp)
target_link_libraries(action75_builtin_reuse_runtime_tests PRIVATE action75_native_plugin d3d12 psapi)
set_target_properties(action75_builtin_reuse_runtime_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY
    "$<1:${CMAKE_CURRENT_BINARY_DIR}/builtin-reuse-tests>")
stage_action75_worker(action75_builtin_reuse_runtime_tests)
add_test(NAME native_builtin_reuse_runtime COMMAND action75_builtin_reuse_runtime_tests
    "${ACTION75_ROOT}/wallpapers-native" 1)
set_tests_properties(native_builtin_reuse_runtime PROPERTIES TIMEOUT 120)
add_executable(action75_builtin_device_lifetime_tests tests/BuiltinDeviceLifetimeTests.cpp src/NativePluginWorker12.cpp)
target_include_directories(action75_builtin_device_lifetime_tests PRIVATE src include)
target_link_libraries(action75_builtin_device_lifetime_tests PRIVATE d3d12 dxgi)
add_test(NAME native_builtin_device_lifetime COMMAND action75_builtin_device_lifetime_tests)
set_tests_properties(native_builtin_device_lifetime PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
