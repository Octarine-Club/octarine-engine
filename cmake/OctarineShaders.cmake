# Octarine Engine - Offline Multi-Language Shader Compilation Helper
#
# Invokes the standalone host-only `octarine-shaderc` CLI (zero runtime compiler deps)
# with DEPFILE incremental rebuilds and per-platform backend target filtering.
#
# Usage:
#   include(OctarineShaders)
#   octarine_compile_shaders(
#       TARGET my_game_shaders
#       SOURCES assets/shaders/hit_flash.slang assets/shaders/custom.shader.json
#       OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
#       SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}"
#       TARGETS spv msl dxil
#       INCLUDE_DIRS "${OCTARINE_ENGINE_DIR}/shaders/lib"
#   )

option(OCTARINE_SHADERS_STRICT "Fail CMake configure if octarine-shaderc is missing for unbuilt shaders" OFF)

function(octarine_default_shader_targets OUT_VAR)
    if (ANDROID)
        set(${OUT_VAR} "spv" PARENT_SCOPE)
    elseif (APPLE)
        set(${OUT_VAR} "msl" PARENT_SCOPE)
    elseif (WIN32)
        set(${OUT_VAR} "dxil;spv" PARENT_SCOPE)
    elseif (EMSCRIPTEN)
        set(${OUT_VAR} "wgsl" PARENT_SCOPE)
    else ()
        set(${OUT_VAR} "spv" PARENT_SCOPE)
    endif ()
endfunction()

function(octarine_find_shaderc OUT_VAR)
    if (DEFINED OCTARINE_SHADERC_EXE AND EXISTS "${OCTARINE_SHADERC_EXE}")
        set(${OUT_VAR} "${OCTARINE_SHADERC_EXE}" PARENT_SCOPE)
        return()
    endif ()
    if (DEFINED ENV{OCTARINE_SHADERC} AND EXISTS "$ENV{OCTARINE_SHADERC}")
        set(${OUT_VAR} "$ENV{OCTARINE_SHADERC}" PARENT_SCOPE)
        return()
    endif ()
    find_program(_oct_shaderc_found
        NAMES octarine-shaderc octarine-shaderc.exe
        HINTS
            "$ENV{OCTARINE_SHADER_TOOLS_DIR}/bin"
            "$ENV{OCTARINE_SHADER_TOOLS_DIR}"
            "$ENV{HOME}/.cache/octarine/shader-tools/bin"
            "$ENV{USERPROFILE}/.cache/octarine/shader-tools/bin"
            "${CMAKE_BINARY_DIR}/tools/octarine-shaderc/bin"
            "${CMAKE_SOURCE_DIR}/build/tools/octarine-shaderc/bin"
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../build/tools/octarine-shaderc/bin"
            "${OCTARINE_SDK_DIR}/bin"
    )
    if (_oct_shaderc_found)
        set(${OUT_VAR} "${_oct_shaderc_found}" PARENT_SCOPE)
    else ()
        set(${OUT_VAR} "" PARENT_SCOPE)
    endif ()
endfunction()

function(octarine_compile_shaders)
    cmake_parse_arguments(ARG "IN_PLACE" "TARGET;OUTPUT_DIR;SOURCE_ROOT" "SOURCES;TARGETS;INCLUDE_DIRS" ${ARGN})
    if (NOT ARG_TARGET)
        message(FATAL_ERROR "octarine_compile_shaders: TARGET is required.")
    endif ()

    octarine_find_shaderc(_shaderc_exe)
    if (NOT _shaderc_exe)
        if (OCTARINE_SHADERS_STRICT)
            message(FATAL_ERROR "octarine-shaderc not found. Build tools/octarine-shaderc or set OCTARINE_SHADERC_EXE.")
        endif ()
        message(STATUS "Octarine: octarine-shaderc not found; skipping offline shader compile target '${ARG_TARGET}' (using prebuilt artifacts).")
        add_custom_target(${ARG_TARGET})
        return()
    endif ()

    if (NOT ARG_TARGETS)
        octarine_default_shader_targets(ARG_TARGETS)
    endif ()
    if (NOT ARG_IN_PLACE AND NOT ARG_OUTPUT_DIR)
        set(ARG_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
    endif ()

    list(JOIN ARG_TARGETS "," _targets_csv)
    set(_inc_args)
    list(APPEND ARG_INCLUDE_DIRS "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../shaders/lib")
    list(REMOVE_DUPLICATES ARG_INCLUDE_DIRS)
    foreach (_inc IN LISTS ARG_INCLUDE_DIRS)
        if (EXISTS "${_inc}")
            list(APPEND _inc_args -I "${_inc}")
        endif ()
    endforeach ()

    set(_source_root_args)
    if (ARG_SOURCE_ROOT)
        get_filename_component(_source_root_abs "${ARG_SOURCE_ROOT}" ABSOLUTE)
        set(_source_root_args --source-root "${_source_root_abs}")
    endif ()

    set(_all_outputs)
    foreach (_src IN LISTS ARG_SOURCES)
        get_filename_component(_src_abs "${_src}" ABSOLUTE)
        get_filename_component(_src_dir "${_src_abs}" DIRECTORY)
        get_filename_component(_src_name "${_src_abs}" NAME)

        if (ARG_IN_PLACE)
            set(_out_dir "${_src_dir}")
        else ()
            set(_out_dir "${ARG_OUTPUT_DIR}")
        endif ()

        if (_src_name MATCHES "\\.shader\\.json$")
            set(_meta_out "${_out_dir}/${_src_name}")
            add_custom_command(
                OUTPUT "${_meta_out}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${_out_dir}"
                COMMAND "${_shaderc_exe}" --validate-meta "${_src_abs}"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_src_abs}" "${_meta_out}"
                DEPENDS "${_src_abs}"
                COMMENT "Validating standalone shader manifest ${_src_name}"
                VERBATIM
            )
            list(APPEND _all_outputs "${_meta_out}")
        else ()
            string(REGEX REPLACE "\\.(frag\\.glsl|frag\\.slang|frag\\.hlsl|slang|glsl|frag|hlsl|spv)$" "" _stem "${_src_name}")
            set(_shader_outputs "${_out_dir}/${_stem}.shader.json")
            foreach (_tgt IN LISTS ARG_TARGETS)
                list(APPEND _shader_outputs "${_out_dir}/${_stem}.frag.${_tgt}")
            endforeach ()
            set(_depfile "${CMAKE_CURRENT_BINARY_DIR}/shader_deps/${_stem}.d")
            set(_dep_args)
            if (CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
                set(_dep_args DEPFILE "${_depfile}")
            endif ()
            add_custom_command(
                OUTPUT ${_shader_outputs}
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${_out_dir}" "${CMAKE_CURRENT_BINARY_DIR}/shader_deps"
                COMMAND "${_shaderc_exe}"
                    --name "${_stem}"
                    --out-dir "${_out_dir}"
                    --targets "${_targets_csv}"
                    --depfile "${_depfile}"
                    ${_source_root_args}
                    ${_inc_args}
                    "${_src_abs}"
                DEPENDS "${_src_abs}"
                ${_dep_args}
                COMMENT "Compiling shader ${_src_name} -> [${_targets_csv}]"
                VERBATIM
            )
            list(APPEND _all_outputs ${_shader_outputs})
        endif ()
    endforeach ()

    add_custom_target(${ARG_TARGET} DEPENDS ${_all_outputs})
endfunction()
