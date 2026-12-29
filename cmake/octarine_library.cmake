# Helper to declare an internal STATIC library with the engine's standard compile
# options + warnings. Mirrors the compiler-flag block that used to live in the root
# CMakeLists.txt against a single OctarineEngine target.
#
# Usage:
#   octarine_library(<name> <source> [<source> ...])
#
# Public include directory defaults to $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src> so consumers
# can reach any header under src/ without polluting install interfaces or breaking FetchContent /
# add_subdirectory builds. Feature defines (OCTARINE_WITH_IMGUI etc.) come from octarine_core's
# PUBLIC compile_definitions; consumers pick them up transitively.

# Shared compiler standard, include roots, and warning/optimization flags for internal targets.
function(octarine_apply_target_flags NAME)
    set_target_properties(${NAME} PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
            POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(${NAME} PUBLIC
            "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>"
            "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/libs>"
    )
    if (LUA_INCLUDE_DIR)
        target_include_directories(${NAME} PUBLIC "$<BUILD_INTERFACE:${LUA_INCLUDE_DIR}>")
    endif ()

    if (MSVC)
        target_compile_options(${NAME} PRIVATE
                /W4
                /permissive-
                /bigobj
                /w14242
                /w14244
                /w14254
                /w44456
                /w44457
                /w44458
                /w44459
                /wd4201
                /wd5321
        )
        if (NOT CMAKE_GENERATOR MATCHES "Ninja")
            target_compile_options(${NAME} PRIVATE /MP)
        endif ()
        # Warnings-as-errors + IEEE-754 precise math + optional x86 arch baseline
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${NAME} PRIVATE /WX)
        else ()
            target_compile_options(${NAME} PRIVATE $<IF:$<CONFIG:Debug>,,-WX>)
        endif ()
        target_compile_options(${NAME} PRIVATE /fp:precise)
        if (OCTARINE_ARCH_FLAG)
            target_compile_options(${NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
        endif ()
        if (OCTARINE_GENERATE_SYMBOLS)
            target_compile_options(${NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:/Z7>)
        endif ()
    else ()
        target_compile_options(${NAME} PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Wshadow
                -Wconversion
                -Wfatal-errors
        )
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${NAME} PRIVATE -Werror)
        else ()
            target_compile_options(${NAME} PRIVATE $<IF:$<CONFIG:Debug>,,-Werror>)
        endif ()
        target_compile_options(${NAME} PRIVATE
                -ffp-contract=off
                $<$<NOT:$<CONFIG:Debug>>:-fno-math-errno>
                $<$<NOT:$<CONFIG:Debug>>:-fno-trapping-math>
        )
        if (NOT ANDROID)
            if (OCTARINE_ARCH_FLAG)
                target_compile_options(${NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
            endif ()
            if (OCTARINE_COMPILER_WORKAROUND_FLAGS)
                target_compile_options(${NAME} PRIVATE "$<$<NOT:$<CONFIG:Debug>>:${OCTARINE_COMPILER_WORKAROUND_FLAGS}>")
            endif ()
        endif ()
        target_compile_options(${NAME} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>
                $<$<NOT:$<CONFIG:Debug>>:-fdata-sections>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility=hidden>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility-inlines-hidden>
        )
        if (OCTARINE_FRAME_POINTER_FLAGS)
            target_compile_options(${NAME} PRIVATE ${OCTARINE_FRAME_POINTER_FLAGS})
        endif ()
        if (OCTARINE_GENERATE_SYMBOLS)
            if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
                target_compile_options(${NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:-gline-tables-only>)
            else ()
                target_compile_options(${NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:-g1>)
            endif ()
        endif ()
    endif ()
endfunction()

function(octarine_library NAME)
    cmake_parse_arguments(ARG "" "PCH_ANCHOR" "" ${ARGN})
    set(_sources ${ARG_UNPARSED_ARGUMENTS})
    add_library(${NAME} STATIC ${_sources})
    octarine_apply_target_flags(${NAME})

    if (OCTARINE_ENABLE_PCH AND NOT OCTARINE_ENABLE_LINTING
            AND NOT (OCTARINE_DISABLE_GAME_MODULE_PCH AND NAME STREQUAL "octarine_game_module"))
        set(_pch_anchor "${ARG_PCH_ANCHOR}")
        if (NOT _pch_anchor)
            set(_pch_anchor "octarine_pch_anchor")
        endif ()
        if (TARGET ${_pch_anchor})
            target_precompile_headers(${NAME} REUSE_FROM ${_pch_anchor})
        else ()
            target_precompile_headers(${NAME} PRIVATE "${PROJECT_SOURCE_DIR}/src/General/OctarinePch.h")
        endif ()
    endif ()
endfunction()
