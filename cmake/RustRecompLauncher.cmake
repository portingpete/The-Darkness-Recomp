# Same native target and toolchain as our existing Rust movement library.
set(rl_source "${CMAKE_SOURCE_DIR}/runtime/recomp_launcher/src")
set(rl_output "${CMAKE_BINARY_DIR}/rust-recomp-launcher")
set(rl_lib "${rl_output}/${CMAKE_STATIC_LIBRARY_PREFIX}dark_recomp_launcher${CMAKE_STATIC_LIBRARY_SUFFIX}")
set(rl_args --crate-name dark_recomp_launcher --edition 2021 --target "${DARK_MOVEMENT_TARGET}" "${rl_source}/lib.rs")
# Recompile even if a checkout restored source timestamps. Keep the last output
# timestamp when the compiled bytes match, as with DarkRustResourceWait.
add_custom_target(DarkRustLauncherBuild
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${rl_output}"
    COMMAND "${DARK_MOVEMENT_RUSTC}" ${rl_args} --crate-type staticlib
        -C panic=abort -C opt-level=3 -C embed-bitcode=no -o "${rl_lib}.fresh"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${rl_lib}.fresh" "${rl_lib}"
    BYPRODUCTS "${rl_lib}" SOURCES "${rl_source}/lib.rs" "${rl_source}/channel.rs" VERBATIM)
add_library(DarkRustLauncher STATIC IMPORTED GLOBAL)
set_target_properties(DarkRustLauncher PROPERTIES IMPORTED_LOCATION "${rl_lib}")
add_dependencies(DarkRustLauncher DarkRustLauncherBuild)
target_link_libraries(DarkRuntime PUBLIC DarkRustLauncher)
target_sources(DarkRuntime PRIVATE runtime/native/recomp_launcher.cpp)
if(BUILD_TESTING)
    set(rl_tests "${rl_output}/launcher_tests${CMAKE_EXECUTABLE_SUFFIX}")
    add_custom_command(OUTPUT "${rl_tests}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${rl_output}"
        COMMAND "${DARK_MOVEMENT_RUSTC}" ${rl_args} --test -o "${rl_tests}"
        DEPENDS "${rl_source}/lib.rs" "${rl_source}/channel.rs" "${rl_source}/tests.rs" VERBATIM)
    add_custom_target(DarkRustLauncherTests ALL DEPENDS "${rl_tests}")
    add_test(NAME LauncherSessionContract COMMAND "${rl_tests}")
    set_tests_properties(LauncherSessionContract PROPERTIES TIMEOUT 20)
endif()
