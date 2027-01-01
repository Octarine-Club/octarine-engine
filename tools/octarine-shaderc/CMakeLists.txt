# Standalone host-only offline shader compiler, ABI validator, and reflection emitter.
# Isolated from root vcpkg.json and engine runtime targets (zero compiler deps in shipped binaries).
# Vendors 2-file SPIRV-Reflect (Apache-2.0) and invokes prebuilt external CLIs (slangc, glslc, dxc,
# spirv-val, shadercross) via argument arrays by default.

cmake_minimum_required(VERSION 3.20)
project(octarine_shaderc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(OCTARINE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in all configurations" OFF)
option(OCTARINE_SHADERC_BUILD_CLI "Build octarine-shaderc CLI executable" ON)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif ()

set(OCTARINE_NLOHMANN_JSON_INCLUDE_DIR "" CACHE PATH "Optional directory containing nlohmann/json.hpp")
if (NOT TARGET nlohmann_json::nlohmann_json)
    find_package(nlohmann_json CONFIG QUIET)
endif ()

if (NOT TARGET nlohmann_json::nlohmann_json AND NOT OCTARINE_NLOHMANN_JSON_INCLUDE_DIR)
    # Probe common engine vcpkg_installed locations so standalone builds need no extra flags.
    file(GLOB _vcpkg_json_candidates
        "${CMAKE_CURRENT_LIST_DIR}/../../build/*/vcpkg_installed/*/include/nlohmann/json.hpp"
    )
    list(LENGTH _vcpkg_json_candidates _cand_len)
    if (_cand_len GREATER 0)
        list(GET _vcpkg_json_candidates 0 _first_json)
        get_filename_component(_nlohmann_dir "${_first_json}" DIRECTORY)
        get_filename_component(OCTARINE_NLOHMANN_JSON_INCLUDE_DIR "${_nlohmann_dir}" DIRECTORY)
    endif ()
endif ()

function(_octarine_shaderc_apply_warnings TARGET)
    set_target_properties(${TARGET} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON
    )
    if (MSVC)
        target_compile_options(${TARGET} PRIVATE
            /W4 /permissive- /utf-8
            /w14242 /w14244 /w14254 /w44456 /w44457 /w44458 /w44459
        )
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${TARGET} PRIVATE /WX)
        else ()
            target_compile_options(${TARGET} PRIVATE $<IF:$<CONFIG:Debug>,,/WX>)
        endif ()
        target_compile_definitions(${TARGET} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    else ()
        target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${TARGET} PRIVATE -Werror)
        else ()
            target_compile_options(${TARGET} PRIVATE $<IF:$<CONFIG:Debug>,,-Werror>)
        endif ()
    endif ()
endfunction()

add_library(octarine_spirv_reflect STATIC
    third_party/spirv-reflect/spirv_reflect.c
)
set_target_properties(octarine_spirv_reflect PROPERTIES POSITION_INDEPENDENT_CODE ON)
# Upstream SPIRV-Reflect places debug assert() right before its own graceful EOF/range error
# returns (e.g. ReadU32); define NDEBUG on this vendored C library so malformed SPIR-V inputs
# return SPV_REFLECT_RESULT_ERROR_* cleanly while ASan/UBSan still catch real memory/UB bugs.
target_compile_definitions(octarine_spirv_reflect PRIVATE NDEBUG)
target_include_directories(octarine_spirv_reflect SYSTEM PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/third_party/spirv-reflect"
    "${CMAKE_CURRENT_LIST_DIR}/third_party/spirv-reflect/include"
)
if (MSVC)
    target_compile_options(octarine_spirv_reflect PRIVATE /w)
else ()
    target_compile_options(octarine_spirv_reflect PRIVATE -w)
endif ()

add_library(octarine_shaderc_core STATIC
    src/Reflector.cpp
)
target_include_directories(octarine_shaderc_core PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/src"
)
target_link_libraries(octarine_shaderc_core PRIVATE octarine_spirv_reflect)
if (TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(octarine_shaderc_core PRIVATE nlohmann_json::nlohmann_json)
elseif (OCTARINE_NLOHMANN_JSON_INCLUDE_DIR)
    target_include_directories(octarine_shaderc_core SYSTEM PRIVATE "${OCTARINE_NLOHMANN_JSON_INCLUDE_DIR}")
else ()
    message(FATAL_ERROR "nlohmann/json.hpp not found. Pass -DCMAKE_PREFIX_PATH=<vcpkg_installed> or -DOCTARINE_NLOHMANN_JSON_INCLUDE_DIR=<dir>.")
endif ()
_octarine_shaderc_apply_warnings(octarine_shaderc_core)

if (OCTARINE_SHADERC_BUILD_CLI)
    add_executable(octarine-shaderc
        src/main.cpp
        src/Process.cpp
        src/Compiler.cpp
    )
    target_link_libraries(octarine-shaderc PRIVATE octarine_shaderc_core)
    if (TARGET nlohmann_json::nlohmann_json)
        target_link_libraries(octarine-shaderc PRIVATE nlohmann_json::nlohmann_json)
    elseif (OCTARINE_NLOHMANN_JSON_INCLUDE_DIR)
        target_include_directories(octarine-shaderc SYSTEM PRIVATE "${OCTARINE_NLOHMANN_JSON_INCLUDE_DIR}")
    endif ()

    set_target_properties(octarine-shaderc PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_CURRENT_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_CURRENT_BINARY_DIR}/bin"
    )
    _octarine_shaderc_apply_warnings(octarine-shaderc)
endif ()
