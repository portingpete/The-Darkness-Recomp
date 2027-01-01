find_program(DARK_XDF_CARGO cargo HINTS "$ENV{USERPROFILE}/.cargo/bin" REQUIRED)
set(DARK_XDF_ROOT "${CMAKE_BINARY_DIR}/rust-xdf")
set(DARK_XDF_LIBRARY "${DARK_XDF_ROOT}/dark_xdf.lib")
add_custom_target(DarkRustXdfBuild
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/build_rust_static.py"
        --root "${CMAKE_SOURCE_DIR}" --crate xdf --output "${DARK_XDF_LIBRARY}" --cargo "${DARK_XDF_CARGO}"
    BYPRODUCTS "${DARK_XDF_LIBRARY}" VERBATIM)
add_library(DarkRustXdf STATIC IMPORTED GLOBAL)
set_target_properties(DarkRustXdf PROPERTIES IMPORTED_LOCATION "${DARK_XDF_LIBRARY}")
add_dependencies(DarkRustXdf DarkRustXdfBuild)
target_sources(DarkRuntime PRIVATE runtime/native/scene_texture_cache.cpp)
target_compile_definitions(DarkRuntime PRIVATE DARK_XDF_TEXTURES=1)
target_link_libraries(DarkRuntime PUBLIC DarkRustXdf userenv ws2_32 ntdll)
if(BUILD_TESTING)
    add_test(NAME XdfTextureDirectoryContract
        COMMAND "${DARK_XDF_CARGO}" test --manifest-path "${CMAKE_SOURCE_DIR}/runtime/xdf/Cargo.toml"
            --locked --lib --target x86_64-pc-windows-msvc --target-dir "${DARK_XDF_ROOT}/cargo")
    set_tests_properties(XdfTextureDirectoryContract PROPERTIES TIMEOUT 120)
endif()
