# Development IR-PGO pilot. Call dark_configure_pgo_pilot() after CPU libraries,
# app/tests and the normal native compilation stamp have been declared.
include_guard(GLOBAL)

set(DARK_PGO_MODE OFF CACHE STRING "Development PGO pilot: OFF, GENERATE, USE")
set_property(CACHE DARK_PGO_MODE PROPERTY STRINGS OFF GENERATE USE)
set(DARK_PGO_RAW_DIR "${CMAKE_BINARY_DIR}/pgo-training-raw" CACHE PATH "Training profiles only")
set(DARK_PGO_PROFILE "" CACHE FILEPATH "Immutable SHA256-named profdata for USE")
set(DARK_PGO_MANIFEST "" CACHE FILEPATH "Merged profile provenance manifest")
set(DARK_PGO_AOT_BUILD "${CMAKE_SOURCE_DIR}/build_macos" CACHE PATH "Verified AOT owner build")
set(DARK_PGO_CLANG "/Library/Developer/CommandLineTools/usr/bin/clang++" CACHE FILEPATH "Actual compiler driver (retain its C++ invocation name)")
set(DARK_PGO_PROFDATA "/Library/Developer/CommandLineTools/usr/bin/llvm-profdata" CACHE FILEPATH "Matching profile tool")
set(DARK_PGO_RESOURCE_DIR "" CACHE PATH "Compiler-reported resource directory")
set(DARK_PGO_RUNTIME "" CACHE FILEPATH "Exact libclang_rt.profile_osx.a used for generation")

function(dark_configure_pgo_pilot)
    if(NOT DARK_PGO_MODE MATCHES "^(OFF|GENERATE|USE)$")
        message(FATAL_ERROR "DARK_PGO_MODE must be OFF, GENERATE, or USE")
    endif()
    if(DARK_PGO_MODE STREQUAL "OFF")
        return() # No compiler/link/dependency changes in normal builds.
    endif()
    if(NOT APPLE OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$"
       OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
        message(FATAL_ERROR "This bounded pilot requires native Apple Silicon / AppleClang")
    endif()
    if(NOT DARK_PGO_RUNTIME OR NOT DARK_PGO_RESOURCE_DIR)
        message(FATAL_ERROR "PGO requires the measured DARK_PGO_RESOURCE_DIR and DARK_PGO_RUNTIME")
    endif()
    set(pgo_targets DarkRecompPPC DarkRuntime DarkMacPlatform)
    foreach(target IN LISTS pgo_targets)
        if(NOT TARGET ${target})
            message(FATAL_ERROR "PGO target not available: ${target}; invoke this after target declaration")
        endif()
        get_target_property(kind ${target} TYPE)
        if(NOT kind STREQUAL "STATIC_LIBRARY")
            message(FATAL_ERROR "Review propagation before changing the pilot's static-library scope")
        endif()
        # Same diagnostic flag in both phases keeps normalized commands equal.
        # Missing/unprofiled records remain visible and need an explicit audit;
        # a mismatched function hash must never silently fall back.
        target_compile_options(${target} PRIVATE -Werror=profile-instr-out-of-date)
    endforeach()

    if(DARK_PGO_MODE STREQUAL "GENERATE")
        foreach(target IN LISTS pgo_targets)
            target_compile_options(${target} PRIVATE
                "-fprofile-generate=${DARK_PGO_RAW_DIR}" -fprofile-update=atomic)
            # INTERFACE is intentional: the archive step gets no compiler flag,
            # but every app/test consuming instrumented objects links the runtime.
            target_link_options(${target} INTERFACE -fprofile-generate)
        endforeach()
        set(profile_sha "none")
        set(instrumented 1)
    else()
        if(NOT EXISTS "${DARK_PGO_PROFILE}" OR NOT EXISTS "${DARK_PGO_MANIFEST}")
            message(FATAL_ERROR "USE requires an existing verified profile and manifest")
        endif()
        file(SHA256 "${DARK_PGO_PROFILE}" profile_sha)
        file(SHA256 "${DARK_PGO_MANIFEST}" profile_manifest_sha)
        get_filename_component(profile_stem "${DARK_PGO_PROFILE}" NAME_WE)
        string(LENGTH "${profile_stem}" stem_length)
        if(NOT stem_length EQUAL 64 OR NOT profile_stem MATCHES "^[0-9a-f]+$"
           OR NOT profile_stem STREQUAL profile_sha)
            message(FATAL_ERROR "USE profdata must have its SHA256 as its filename stem")
        endif()
        set(helper "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/profile_macos.py")
        set(verify_args verify --root "${CMAKE_SOURCE_DIR}" --build "${CMAKE_BINARY_DIR}"
            --aot-build "${DARK_PGO_AOT_BUILD}" --clang "${DARK_PGO_CLANG}"
            --profdata "${DARK_PGO_PROFDATA}" --runtime "${DARK_PGO_RUNTIME}"
            --resource-dir "${DARK_PGO_RESOURCE_DIR}"
            --profile "${DARK_PGO_PROFILE}" --manifest "${DARK_PGO_MANIFEST}"
            --manifest-sha "${profile_manifest_sha}")
        # Do not read this new build's CMakeCache/compile_commands during its
        # first configure: CMake publishes them at the end of generation.
        # Full verification is an unconditional prerequisite of every selected
        # object target, after assets/AOT validation and before compilation.
        add_custom_target(VerifyPGOPilot
            COMMAND "${Python3_EXECUTABLE}" "${helper}" ${verify_args} VERBATIM)
        if(TARGET VerifyNativeAssets)
            add_dependencies(VerifyPGOPilot VerifyNativeAssets)
        endif()
        if(TARGET VerifyAOT)
            add_dependencies(VerifyPGOPilot VerifyAOT)
        endif()
        foreach(target IN LISTS pgo_targets)
            target_compile_options(${target} PRIVATE "-fprofile-use=${DARK_PGO_PROFILE}")
            add_dependencies(${target} VerifyPGOPilot)
        endforeach()
        set(instrumented 0)
    endif()

    # App stays uninstrumented. No library preprocessor branch changes between
    # GENERATE and USE; existing strict FP/volatile/weak/noinline settings stay.
    if(TARGET DarkRecomp)
        target_compile_definitions(DarkRecomp PRIVATE
            DARK_PGO_BUILD_MODE="${DARK_PGO_MODE}" DARK_PGO_PROFILE_SHA256="${profile_sha}"
            DARK_PGO_BUILD_INSTRUMENTED=${instrumented})
    endif()
endfunction()
