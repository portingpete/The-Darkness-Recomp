# Check contents on every build: restored files can have older timestamps than
# object files. A forced include invalidates every native translation unit;
# detect_mismatch prevents accidentally linking different native revisions.
function(_dark_collect_native_targets directory output)
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(child IN LISTS children)
        # FetchContent dependencies declare their own project. Their sources
        # do not depend on this game's native revision stamp.
        get_directory_property(child_project_source DIRECTORY "${child}" DEFINITION PROJECT_SOURCE_DIR)
        if(child_project_source STREQUAL CMAKE_SOURCE_DIR)
            _dark_collect_native_targets("${child}" child_targets)
            list(APPEND targets ${child_targets})
        endif()
    endforeach()
    set("${output}" "${targets}" PARENT_SCOPE)
endfunction()

function(dark_enable_native_compilation_stamp)
    set(stamp "${CMAKE_BINARY_DIR}/native_inputs.h")
    set(stamp_tool "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/update_native_stamp.py")
    set(asset_arguments)
    if(DEFINED DARK_NATIVE_ASSETS_MANIFEST)
        list(APPEND asset_arguments --assets-manifest "${DARK_NATIVE_ASSETS_MANIFEST}")
    endif()
    add_custom_target(VerifyNativeInputs
        COMMAND "${Python3_EXECUTABLE}" "${stamp_tool}"
            --root "${CMAKE_SOURCE_DIR}" --output "${stamp}" ${asset_arguments}
        BYPRODUCTS "${stamp}" "${CMAKE_BINARY_DIR}/native_inputs.json"
        VERBATIM)
    if(TARGET VerifyNativeAssets)
        add_dependencies(VerifyNativeInputs VerifyNativeAssets)
    endif()
    _dark_collect_native_targets("${CMAKE_CURRENT_SOURCE_DIR}" native_targets)
    foreach(native_target IN LISTS native_targets)
        get_target_property(native_type "${native_target}" TYPE)
        if(NOT native_target STREQUAL "DarkRecompPPC" AND
           (native_type STREQUAL "STATIC_LIBRARY" OR native_type STREQUAL "EXECUTABLE"))
            add_dependencies("${native_target}" VerifyNativeInputs)
            if(MSVC)
                target_compile_options("${native_target}" PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/FI${stamp}>")
            else()
                target_compile_options("${native_target}" PRIVATE -include "${stamp}")
            endif()
        endif()
    endforeach()
endfunction()
