# Native Apple Silicon host. The Windows target remains in the root file.
if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    message(FATAL_ERROR "DarkRecomp for macOS requires an Apple Silicon host. Run CMake outside Rosetta.")
endif()
if(CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    message(FATAL_ERROR "Only -DCMAKE_OSX_ARCHITECTURES=arm64 is supported.")
endif()
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "Apple Silicon only" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)
include(CTest)
set(DARK_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated" CACHE PATH "Verified AOT output")
set(DARK_STALL_PROFILER OFF CACHE BOOL "Enable runtime stall profiler")
set(DARK_XMA_ROOT "${CMAKE_BINARY_DIR}/deps/ffmpeg-darkxma" CACHE PATH "Native patched XMA codec")
set(DARK_SIMDE "${CMAKE_SOURCE_DIR}/refs/UnleashedRecomp/tools/XenonRecomp/thirdparty/simde")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/recompile.py"
    --output "${DARK_GENERATED_DIR}" --verify RESULT_VARIABLE DARK_AOT_STATUS)
if(NOT DARK_AOT_STATUS EQUAL 0)
    message(FATAL_ERROR "AOT verification failed. Run tools/build_macos.sh to generate the translation.")
endif()
include("${DARK_GENERATED_DIR}/sources.cmake")
add_custom_target(VerifyAOT
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/recompile.py"
        --output "${DARK_GENERATED_DIR}" --verify VERBATIM)
add_library(DarkRecompPPC STATIC ${DARK_PPC_SOURCES})
add_dependencies(DarkRecompPPC VerifyAOT)
target_include_directories(DarkRecompPPC PUBLIC "${DARK_GENERATED_DIR}" "${DARK_SIMDE}")
target_compile_options(DarkRecompPPC PRIVATE -ffp-model=strict -ffp-contract=off -Wno-ignored-attributes)
target_compile_definitions(DarkRecompPPC PUBLIC DARK_NATIVE_SSSE3=0)
target_compile_definitions(DarkRecompPPC PRIVATE DARK_MAC_GUEST_THREAD_TRACE_HOOK=1)

add_library(DarkMacPlatform STATIC platform/macos/native_shim.mm platform/macos/settings_shim.mm)
target_include_directories(DarkMacPlatform PUBLIC "${CMAKE_SOURCE_DIR}/platform/macos" "${CMAKE_SOURCE_DIR}")
target_compile_options(DarkMacPlatform PRIVATE -fobjc-arc)
target_link_libraries(DarkMacPlatform PUBLIC Threads::Threads
    "-framework Foundation" "-framework AppKit" "-framework GameController"
    "-framework CoreFoundation" "-framework CoreGraphics" "-framework CoreText" "-framework AudioToolbox"
    "-framework CoreAudio")

add_library(DarkXmaRaw STATIC runtime/native/xma_raw_decoder.cpp)
target_include_directories(DarkXmaRaw PRIVATE "${DARK_XMA_ROOT}/include")
target_link_libraries(DarkXmaRaw PUBLIC "${DARK_XMA_ROOT}/lib/libavcodec.a"
    "${DARK_XMA_ROOT}/lib/libavutil.a" "-framework CoreFoundation" "-framework AudioToolbox")

add_library(DarkRuntime STATIC
    runtime/native/runtime.cpp runtime/native/kernel.cpp runtime/native/dispatcher.cpp
    runtime/native/filesystem.cpp runtime/native/storage.cpp runtime/native/guest_runner.cpp
    runtime/native/input.cpp runtime/native/xma_bridge.cpp platform/macos/audio_driver.mm
    runtime/native/xex_image.cpp runtime/native/native_menu_assets.cpp
    runtime/native/language_settings.cpp runtime/native/xma_source_probe.cpp runtime/native/video_mods.cpp
    runtime/native/native_menu_text.cpp runtime/native/achievements.cpp runtime/native/achievements_catalog.cpp
    runtime/native/fov_settings.cpp runtime/native/fov_camera.cpp
    runtime/native/draw_distance.cpp runtime/native/movement.cpp runtime/native/movement_settings.cpp
    runtime/native/developer_combat.cpp runtime/native/dualsense_controller.cpp
    runtime/native/graphics_settings.cpp runtime/native/video_settings_menu.cpp
    runtime/native/mouse_look.cpp runtime/native/menu_pointer.cpp runtime/native/keyboard_bindings.cpp
    runtime/native/keyboard_menu.cpp runtime/native/keyboard_menu_guest.cpp
    runtime/native/developer_tools.cpp runtime/native/developer_player.cpp
    runtime/native/developer_missions.cpp runtime/native/developer_invincibility.cpp
    runtime/native/developer_player_lookup.cpp runtime/native/developer_update.cpp
    runtime/native/developer_noclip.cpp runtime/native/developer_darkness.cpp
    runtime/native/developer_weapon_assets.cpp runtime/native/stall_profiler.cpp
    runtime/native/observer_cpu_diagnostic.cpp
    runtime/native/main_world_cpu_diagnostic.cpp
    runtime/native/guest_thread_dispatch_trace.cpp
    runtime/native/application_thread_qos.cpp
    runtime/native/render_frame_witness.cpp
    renderer/engine/render_trace.cpp renderer/engine/stored_geometry.cpp renderer/engine/scene_work.cpp
    renderer/metal/capture/world_mesh.cpp renderer/engine/engine_transforms.cpp
    renderer/engine/engine_texture_constants.cpp renderer/engine/engine_vertex_descriptor.cpp
    renderer/engine/engine_palette.cpp renderer/engine/engine_vertex_program.cpp
    renderer/metal/capture/simple_mesh.cpp renderer/engine/subtitle_font.cpp)
target_include_directories(DarkRuntime PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/native_assets")
target_compile_options(DarkRuntime PRIVATE -ffp-model=strict -ffp-contract=off
    "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_compile_definitions(DarkRuntime PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS DARK_STALL_PROFILER=$<BOOL:${DARK_STALL_PROFILER}>)
target_link_libraries(DarkRuntime PUBLIC DarkRecompPPC DarkMacPlatform DarkXmaRaw)

include("${CMAKE_SOURCE_DIR}/cmake/RustMovement.cmake")
include("${CMAKE_SOURCE_DIR}/cmake/RustRecompLauncher.cmake")

set(DARK_MENU_TEXT_HEADER "${CMAKE_BINARY_DIR}/native_assets/native_menu_text.generated.h")
set(DARK_MAC_ICON "${CMAKE_BINARY_DIR}/native_assets/darkrecomp.icns")
set(DARK_VIDEO_MENU "${CMAKE_BINARY_DIR}/native_assets/CubeWnd.pc.xcr")
set(DARK_VIDEO_MENU_RUSSIAN "${CMAKE_BINARY_DIR}/native_assets/CubeWnd.pc.ru.xcr")
set(DARK_VIDEO_ARCHIVE "${CMAKE_BINARY_DIR}/native_assets/GameContext_Create.pc.xdf")
set(DARK_NATIVE_ASSETS_MANIFEST "${CMAKE_BINARY_DIR}/native_assets.manifest.json")
set(DARK_SHADER_DIR "${CMAKE_BINARY_DIR}/native_shaders")
set(DARK_SHADER_HEADERS
    "${DARK_SHADER_DIR}/engine_vertex_template.generated.h"
    "${DARK_SHADER_DIR}/engine_world_template.generated.h"
    "${DARK_SHADER_DIR}/engine_world_fragments.generated.h"
    "${DARK_SHADER_DIR}/engine_world_fragment_bindings.generated.h")
# Regenerate in isolation on every build, then publish byte differences only.
# Restored older mtimes must not hide changed generators, inputs or outputs.
add_custom_target(VerifyNativeAssets
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/verify_native_assets.py"
        --root "${CMAKE_SOURCE_DIR}" --build "${CMAKE_BINARY_DIR}"
        --deployment "${CMAKE_OSX_DEPLOYMENT_TARGET}"
    BYPRODUCTS "${DARK_NATIVE_ASSETS_MANIFEST}" "${DARK_MENU_TEXT_HEADER}"
        "${DARK_MAC_ICON}" ${DARK_SHADER_HEADERS} "${DARK_VIDEO_MENU}"
        "${DARK_VIDEO_MENU_RUSSIAN}" "${DARK_VIDEO_ARCHIVE}"
        "${DARK_VIDEO_MENU}.source.sha256"
    VERBATIM)
add_custom_target(NativeMenuText)
add_dependencies(NativeMenuText VerifyNativeAssets)
add_dependencies(DarkRuntime NativeMenuText)

add_custom_target(NativeShaders)
add_dependencies(NativeShaders VerifyNativeAssets)
add_dependencies(DarkRuntime NativeShaders)
target_include_directories(DarkRuntime PRIVATE "${DARK_SHADER_DIR}")
add_subdirectory(renderer/metal)
target_sources(DarkMetal PRIVATE ${DARK_SHADER_HEADERS})
add_dependencies(DarkMetal NativeShaders)
target_include_directories(DarkMetal PRIVATE "${DARK_SHADER_DIR}")
target_link_libraries(DarkMetal PUBLIC DarkRuntime)

add_executable(DarkRecomp MACOSX_BUNDLE app/macos/main.mm
    app/windows/display_settings.cpp app/windows/keyboard_settings.cpp app/windows/mouse_settings.cpp
    runtime/native/application_poll.cpp runtime/native/light_flicker.cpp)
target_link_libraries(DarkRecomp PRIVATE DarkMetal)
target_compile_options(DarkRecomp PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_link_options(DarkRecomp PRIVATE -Wl,-stack_size,0x4000000)
set_target_properties(DarkRecomp PROPERTIES MACOSX_BUNDLE_BUNDLE_NAME "The Darkness Recomp"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.portingpete.darkrecomp"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/app/macos/Info.plist.in")
set_source_files_properties("${DARK_MAC_ICON}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
target_sources(DarkRecomp PRIVATE "${DARK_MAC_ICON}")

add_custom_target(NativeVideoMenu ALL
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_DIR:DarkRecomp>/Contents/Resources"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${DARK_VIDEO_MENU}" "${DARK_VIDEO_MENU_RUSSIAN}"
        "${DARK_VIDEO_ARCHIVE}" "${DARK_VIDEO_MENU}.source.sha256" "$<TARGET_BUNDLE_DIR:DarkRecomp>/Contents/Resources")
add_dependencies(NativeVideoMenu VerifyNativeAssets)
add_dependencies(DarkRecomp NativeVideoMenu)
add_custom_target(SignMacBundle ALL
    COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:DarkRecomp>"
    DEPENDS DarkRecomp NativeVideoMenu VERBATIM)

if(BUILD_TESTING)
    function(dark_mac_test target source)
        add_executable(${target} ${source} ${ARGN})
        target_link_libraries(${target} PRIVATE DarkRuntime)
        target_compile_options(${target} PRIVATE -UNDEBUG)
        add_test(NAME ${target} COMMAND ${target})
        set_tests_properties(${target} PROPERTIES TIMEOUT 45)
    endfunction()
    dark_mac_test(AchievementsCatalogTests tests/achievements_catalog_tests.cpp)
    dark_mac_test(LanguageSettingsTests tests/language_settings_tests.cpp)
    dark_mac_test(KeyboardBindingsTests tests/keyboard_bindings_tests.cpp app/windows/keyboard_settings.cpp)
    dark_mac_test(KeyboardMenuTests tests/keyboard_menu_tests.cpp)
    dark_mac_test(FrameResourceSetTests tests/frame_resource_set_tests.cpp)
    dark_mac_test(FrameLifecycleTests tests/frame_lifecycle_tests.cpp)
    dark_mac_test(RenderFrameWitnessTests tests/render_frame_witness_tests.cpp)
    add_test(NAME RenderFrameWitnessSystemFenvTests COMMAND RenderFrameWitnessTests)
    set_tests_properties(RenderFrameWitnessSystemFenvTests PROPERTIES TIMEOUT 45
        ENVIRONMENT "DARK_MAC_OBSERVER_SYSTEM_FENV=1")
    dark_mac_test(FrameIntegrityTests tests/frame_integrity_tests.cpp)
    dark_mac_test(DrawPoolTests tests/metal_draw_pool_tests.cpp)
    set_tests_properties(DrawPoolTests PROPERTIES TIMEOUT 90
        ENVIRONMENT "DARK_MAC_SPARSE_WORLD_BANK_RESET=0")
    add_test(NAME DrawPoolSparseBankReset COMMAND DrawPoolTests)
    set_tests_properties(DrawPoolSparseBankReset PROPERTIES TIMEOUT 90
        ENVIRONMENT "DARK_MAC_SPARSE_WORLD_BANK_RESET=1")
    add_test(NAME DrawPoolControlBlockCache COMMAND DrawPoolTests)
    set_tests_properties(DrawPoolControlBlockCache PROPERTIES TIMEOUT 90
        ENVIRONMENT "DARK_MAC_WORLD_CONTROL_BLOCK_CACHE=1;DARK_MAC_SPARSE_WORLD_BANK_RESET=0")
    add_test(NAME DrawPoolMissingTextureTrace COMMAND DrawPoolTests)
    set_tests_properties(DrawPoolMissingTextureTrace PROPERTIES TIMEOUT 90
        ENVIRONMENT "DARK_MAC_TRACE_MISSING_TEXTURE=1;DARK_MAC_WORLD_CONTROL_BLOCK_CACHE=0;DARK_MAC_SPARSE_WORLD_BANK_RESET=0")
    dark_mac_test(WorldControlBlockAllocatorTests tests/world_control_block_allocator_tests.cpp)
    dark_mac_test(MacThreadDiagnosticsTests tests/macos_thread_diagnostics_tests.cpp)
    dark_mac_test(ObserverCpuDiagnosticTests tests/observer_cpu_diagnostic_tests.cpp)
    dark_mac_test(MainWorldCpuDiagnosticTests tests/main_world_cpu_diagnostic_tests.cpp)
    set_tests_properties(ObserverCpuDiagnosticTests PROPERTIES TIMEOUT 45)
    dark_mac_test(GuestThreadDispatchTraceTests tests/guest_thread_dispatch_trace_tests.cpp)
    dark_mac_test(ApplicationThreadQosTests tests/application_thread_qos_tests.cpp)
    add_test(NAME MacThreadDiagnosticsEnabled COMMAND MacThreadDiagnosticsTests --enabled)
    set_tests_properties(MacThreadDiagnosticsEnabled PROPERTIES TIMEOUT 45)
    add_test(NAME MacProducerQosPolicy COMMAND MacThreadDiagnosticsTests --policy)
    add_test(NAME MacProducerQosWithDiagnostics COMMAND MacThreadDiagnosticsTests --combined)
    set_tests_properties(MacProducerQosPolicy MacProducerQosWithDiagnostics PROPERTIES TIMEOUT 45)
    dark_mac_test(MouseCapturePolicyTests tests/mouse_capture_policy_tests.cpp)
    dark_mac_test(MacRuntimeTests tests/macos_runtime_tests.cpp)
    set_tests_properties(MacRuntimeTests PROPERTIES
        ENVIRONMENT "DARK_MAC_FIXED_SMALL_GUEST_COPIES=0;DARK_MAC_CACHED_FULL_READ_WRAPPER=0")
    set(DARK_AUDIO_SHUTDOWN_TEST_GAME_DIR "${CMAKE_SOURCE_DIR}/Darkness" CACHE PATH
        "Extracted game directory for the native audio shutdown regression")
    add_test(NAME MacAudioShutdown COMMAND MacRuntimeTests --audio-shutdown "${DARK_AUDIO_SHUTDOWN_TEST_GAME_DIR}")
    set_tests_properties(MacAudioShutdown PROPERTIES TIMEOUT 90
        ENVIRONMENT "DARK_MAC_AUDIO_DEVICE_UID=BuiltInSpeakerDevice")
    foreach(mode IN ITEMS 1 invalid)
        add_test(NAME MacRuntimeSmallCopies${mode} COMMAND MacRuntimeTests)
        set_tests_properties(MacRuntimeSmallCopies${mode} PROPERTIES TIMEOUT 45
            ENVIRONMENT "DARK_MAC_FIXED_SMALL_GUEST_COPIES=${mode};DARK_MAC_CACHED_FULL_READ_WRAPPER=0")
        add_test(NAME MacRuntimeCachedFullReadWrapper${mode} COMMAND MacRuntimeTests)
        set_tests_properties(MacRuntimeCachedFullReadWrapper${mode} PROPERTIES TIMEOUT 45
            ENVIRONMENT "DARK_MAC_FIXED_SMALL_GUEST_COPIES=0;DARK_MAC_CACHED_FULL_READ_WRAPPER=${mode}")
    endforeach()
    add_test(NAME MacRuntimeCachedFullReadWithSmallCopies COMMAND MacRuntimeTests)
    set_tests_properties(MacRuntimeCachedFullReadWithSmallCopies PROPERTIES TIMEOUT 45
        ENVIRONMENT "DARK_MAC_FIXED_SMALL_GUEST_COPIES=1;DARK_MAC_CACHED_FULL_READ_WRAPPER=1")
    add_executable(WorldTextureBindingTests tests/world_texture_binding_tests.cpp)
    target_link_libraries(WorldTextureBindingTests PRIVATE DarkRuntime)
    add_test(NAME WorldTextureBindingContract COMMAND WorldTextureBindingTests "${CMAKE_SOURCE_DIR}/Darkness")
    set_tests_properties(WorldTextureBindingContract PROPERTIES TIMEOUT 30)
    dark_mac_test(ImmediateGeometryCacheTests tests/immediate_geometry_cache_tests.cpp)
    dark_mac_test(WorldVertexMetadataTests tests/world_vertex_metadata_tests.cpp)
    dark_mac_test(WorldVertexPrefixTests tests/world_vertex_prefix_tests.cpp)
    dark_mac_test(CommandTimelineTests tests/command_timeline_tests.cpp)
    target_include_directories(WorldVertexPrefixTests PRIVATE "${CMAKE_BINARY_DIR}/native_shaders")
    add_dependencies(WorldVertexPrefixTests VerifyNativeAssets)
    dark_mac_test(OriginalBCTextureTests tests/original_bc_texture_tests.cpp)
    foreach(suite game_revisions native_menu_text setup_generator recompile vertex_template video_menu world_fragment macos_performance macos_pgo)
        add_test(NAME Python_${suite} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/test_${suite}.py")
        set_tests_properties(Python_${suite} PROPERTIES TIMEOUT 90 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    endforeach()
    # The adversarial render-witness cases each validate a full 60-second cohort.
    set_tests_properties(Python_macos_performance PROPERTIES TIMEOUT 180)
    add_test(NAME MetalRendererSmoke COMMAND DarkRecomp --renderer-smoke --timeout-ms 2000)
    set_tests_properties(MetalRendererSmoke PROPERTIES TIMEOUT 30)
    add_test(NAME MetalRendererSmokeRenderQos COMMAND DarkRecomp --renderer-smoke --timeout-ms 2000)
    set_tests_properties(MetalRendererSmokeRenderQos PROPERTIES TIMEOUT 30
        ENVIRONMENT "DARK_MAC_RENDER_THREAD_QOS=1")
    add_executable(MetalVertexConstantArenaTests "${CMAKE_SOURCE_DIR}/tests/metal_vertex_constant_arena_tests.mm")
    target_link_libraries(MetalVertexConstantArenaTests PRIVATE DarkMetal)
    target_compile_options(MetalVertexConstantArenaTests PRIVATE -fobjc-arc)
    add_test(NAME MetalVertexConstantArena COMMAND MetalVertexConstantArenaTests)
    set_tests_properties(MetalVertexConstantArena PROPERTIES TIMEOUT 90 ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalVertexConstantArenaCache COMMAND MetalVertexConstantArenaTests --cache)
    set_tests_properties(MetalVertexConstantArenaCache PROPERTIES TIMEOUT 90 ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalWorldVertexConstantArena COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldVertexConstantArena PROPERTIES TIMEOUT 90
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_VERTEX_CONSTANT_ARENA=1;DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE=0")
    add_test(NAME MetalWorldVertexConstantArenaCache COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldVertexConstantArenaCache PROPERTIES TIMEOUT 90
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_VERTEX_CONSTANT_ARENA=1;DARK_METAL_VERTEX_CONSTANT_ARENA_CACHE=1")
    add_executable(MetalFragmentBankTests "${CMAKE_SOURCE_DIR}/tests/metal_fragment_bank_tests.mm")
    target_link_libraries(MetalFragmentBankTests PRIVATE DarkMetal)
    target_compile_options(MetalFragmentBankTests PRIVATE -fobjc-arc)
    add_test(NAME MetalFragmentBank COMMAND MetalFragmentBankTests)
    set_tests_properties(MetalFragmentBank PROPERTIES TIMEOUT 90 ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalWorldCompactFragmentBank COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldCompactFragmentBank PROPERTIES TIMEOUT 90
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_COMPACT_FRAGMENT_BANK=1")
    add_test(NAME MetalWorldVertexPrefix64 COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldVertexPrefix64 PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_VERTEX_PREFIX64=1")
    add_test(NAME MetalWorldVertexPrefix128 COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldVertexPrefix128 PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_VERTEX_PREFIX128=1")
    add_test(NAME MetalWorldLogicalBloomDirty COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldLogicalBloomDirty PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_LOGICAL_BLOOM_DIRTY=1")
    add_test(NAME MetalDisplayFetch COMMAND MetalWorldTests --display-fetch-only)
    set_tests_properties(MetalDisplayFetch PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_DISPLAY_FETCH=1")
    add_test(NAME MetalPreclearStencil COMMAND MetalWorldTests --preclear-stencil-only)
    set_tests_properties(MetalPreclearStencil PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_PRECLEAR_STENCIL_DISCARD=1")
    add_test(NAME MetalInactiveHelperBinds COMMAND MetalWorldTests --inactive-helper-binds-only)
    set_tests_properties(MetalInactiveHelperBinds PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalWorldInactiveHelperBinds COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldInactiveHelperBinds PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_SKIP_INACTIVE_HELPER_BINDS=1")
    add_test(NAME MetalWorldStencilInactiveHelperBinds COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldStencilInactiveHelperBinds PROPERTIES TIMEOUT 180
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_IN_ENCODER_STENCIL_CLEAR=1;DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR=1;DARK_METAL_SKIP_INACTIVE_HELPER_BINDS=1")
    add_test(NAME MetalOriginal10DisplayMrt COMMAND MetalWorldTests --original10-mrt-only)
    set_tests_properties(MetalOriginal10DisplayMrt PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalPresentLineageWitness COMMAND MetalWorldTests --present-lineage-only)
    set_tests_properties(MetalPresentLineageWitness PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalWorldOriginal10DisplayMrt COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldOriginal10DisplayMrt PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_ORIGINAL10_DISPLAY_MRT=1")
    add_test(NAME MetalInEncoderStencilClear COMMAND MetalWorldTests --in-encoder-stencil-only)
    set_tests_properties(MetalInEncoderStencilClear PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalWorldInEncoderStencilClear COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldInEncoderStencilClear PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_IN_ENCODER_STENCIL_CLEAR=1")
    add_test(NAME MetalInEncoderPartialStencilClear COMMAND MetalWorldTests --in-encoder-partial-stencil-only)
    set_tests_properties(MetalInEncoderPartialStencilClear PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "MTL_DEBUG_LAYER=1")
    add_test(NAME MetalWorldInEncoderPartialStencilClear COMMAND MetalWorldTests)
    set_tests_properties(MetalWorldInEncoderPartialStencilClear PROPERTIES TIMEOUT 120
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_IN_ENCODER_STENCIL_CLEAR=1;DARK_METAL_IN_ENCODER_PARTIAL_STENCIL_CLEAR=1")
    add_test(NAME MetalShadersCompactFragmentBank COMMAND MetalShaderTests)
    set_tests_properties(MetalShadersCompactFragmentBank PROPERTIES TIMEOUT 300
        ENVIRONMENT "MTL_DEBUG_LAYER=1;DARK_METAL_COMPACT_FRAGMENT_BANK=1")
endif()
install(TARGETS DarkRecomp BUNDLE DESTINATION .)
include("${CMAKE_SOURCE_DIR}/cmake/NativeCompilationStamp.cmake")
dark_enable_native_compilation_stamp()
include("${CMAKE_SOURCE_DIR}/cmake/MacOSPGO.cmake")
dark_configure_pgo_pilot()
