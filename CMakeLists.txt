cmake_minimum_required(VERSION 3.15...4.4)

if (APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment version")
endif ()

# =============================================================================
# Project Definition
# =============================================================================

project(OctarineEngine
        VERSION 0.4.2
        DESCRIPTION "A lightweight 2D game engine of a yellowish-purple color"
        LANGUAGES CXX
)

# Global language standards
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# =============================================================================
# Build Options & Feature Toggles
# =============================================================================

# Engine features
option(OCTARINE_ENABLE_ANDROID "Build with experimental Android shipping support (work-in-progress)" OFF)
option(OCTARINE_WITH_IMGUI "Build with Dear ImGui debug tools" ON)
option(OCTARINE_ENABLE_PROFILING "Enable per-system performance instrumentation" OFF)
option(OCTARINE_FRAME_POINTERS "Emit frame pointers for profiling" OFF)
option(OCTARINE_ENABLE_ALLOC_TRACKING "Enable opt-in per-frame C++/Lua alloc tracking" OFF)
option(OCTARINE_DISALLOW_ALLOC_TRACKING "Disallow enabling alloc tracking in release presets" OFF)
mark_as_advanced(OCTARINE_DISALLOW_ALLOC_TRACKING)
option(OCTARINE_SHIPPED "Build a shipping artifact (loads baked asset manifest, skips filesystem scan)" OFF)
set(_octarine_default_generate_symbols OFF)
if (OCTARINE_SHIPPED)
    set(_octarine_default_generate_symbols ON)
endif ()
option(OCTARINE_GENERATE_SYMBOLS "Generate pre-strip debug symbols for non-Debug targets" ${_octarine_default_generate_symbols})

# Packaging & distribution
set(OCTARINE_PACKAGE_PROJECT "" CACHE PATH "Game project directory to package into a standalone release artifact (empty = no packaging)")
set(OCTARINE_LOG_LEVEL "" CACHE STRING "Compile-time default log level (trace|debug|info|warn|error|critical|off; empty = auto-detect)")
set(_octarine_default_protect_scripts OFF)
if (OCTARINE_SHIPPED AND OCTARINE_PACKAGE_PROJECT)
    set(_octarine_default_protect_scripts ON)
endif ()
option(OCTARINE_PROTECT_SCRIPTS "Compile Lua scripts to stripped bytecode in packaged builds" ${_octarine_default_protect_scripts})
set(OCTARINE_PACKAGE_KEY "" CACHE STRING "256-bit encryption key for AssetPak and script protection; empty = project-derived")
option(OCTARINE_ALLOW_LOOSE_ASSETS "Allow loose config/manifest/asset overrides beside the binary in shipped builds" OFF)

# Compiler & performance tuning
option(OCTARINE_USE_CCACHE "Use ccache or sccache as compiler launcher when available" ON)
option(OCTARINE_ENABLE_PCH "Use precompiled headers for engine and native game module targets" ON)
option(OCTARINE_DISABLE_GAME_MODULE_PCH "Disable precompiled headers for octarine_game_module (for standalone clang-tidy)" OFF)
option(OCTARINE_ENABLE_LTO "Enable Link-Time Optimization (ThinLTO / IPO) for non-Debug engine and benchmark targets" ON)
set(OCTARINE_X86_ARCH "v2" CACHE STRING "x86-64 microarchitecture baseline for optimized builds: v2 (default), v3 (AVX2), or native")
set_property(CACHE OCTARINE_X86_ARCH PROPERTY STRINGS v2 v3 native)
option(OCTARINE_NATIVE_ARCH "Tune optimized builds for host CPU (-march=native; overrides OCTARINE_X86_ARCH, not portable)" OFF)
set(OCTARINE_SANITIZE "OFF" CACHE STRING "Sanitizer instrumentation: OFF, asan (ASan+UBSan), or tsan")
set_property(CACHE OCTARINE_SANITIZE PROPERTY STRINGS OFF asan tsan)

# Tooling, benchmarks, and testing
option(OCTARINE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in all configurations" OFF)
option(OCTARINE_ENABLE_LINTING "Run clang-tidy during compilation" OFF)
option(OCTARINE_ENABLE_BENCHMARKS "Build benchmarks" OFF)
option(OCTARINE_ENABLE_TESTS "Build engine tests" OFF)
option(OCTARINE_BUILD_FUZZERS "Build libFuzzer fuzz targets (requires LLVM Clang with libFuzzer)" OFF)
option(OCTARINE_ENABLE_COVERAGE "Build with source-based code coverage instrumentation (Clang/GCC)" OFF)

# =============================================================================
# Platform Overrides & Constraints
# =============================================================================

# Android is an experimental shipping target (work-in-progress)
if (ANDROID)
    if (NOT OCTARINE_ENABLE_ANDROID)
        message(WARNING "Octarine: Android shipping build support is experimental and work-in-progress. Pass -DOCTARINE_ENABLE_ANDROID=ON to acknowledge and enable.")
    else ()
        message(STATUS "Octarine: Android shipping build support is ENABLED [Experimental]")
    endif ()
    set(OCTARINE_WITH_IMGUI OFF CACHE BOOL "Disabled on Android" FORCE)
    set(OCTARINE_SHIPPED ON CACHE BOOL "Forced ON on Android (manifest loading, no filesystem scan)" FORCE)
endif ()

# Output directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin/debug")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin/release")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin/relwithdebinfo")

# Default compile-time log level resolution
if (NOT OCTARINE_LOG_LEVEL)
    if (OCTARINE_SHIPPED)
        set(_octarine_default_log_level "warn")
    elseif (CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_BUILD_TYPE STREQUAL "")
        set(_octarine_default_log_level "debug")
    else ()
        set(_octarine_default_log_level "info")
    endif ()
else ()
    set(_octarine_default_log_level "${OCTARINE_LOG_LEVEL}")
endif ()

# =============================================================================
# Compiler & Toolchain Configuration
# =============================================================================

# Compiler launcher (ccache / sccache)
if (OCTARINE_USE_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(OCTARINE_COMPILER_CACHE NAMES ccache sccache)
    if (OCTARINE_COMPILER_CACHE)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${OCTARINE_COMPILER_CACHE}")
        set(CMAKE_C_COMPILER_LAUNCHER "${OCTARINE_COMPILER_CACHE}")
        message(STATUS "Octarine: compiler cache ENABLED (${OCTARINE_COMPILER_CACHE})")
    endif ()
endif ()

# Precompiled Header & ccache interoperability
if (OCTARINE_ENABLE_PCH AND NOT OCTARINE_ENABLE_LINTING)
    message(STATUS "Octarine: Precompiled Headers ENABLED")
    if (OCTARINE_COMPILER_CACHE AND (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU"))
        add_compile_options(-fpch-preprocess)
    endif ()
endif ()

# Architecture flags: portable x86-64-v2 baseline by default, opt-in v3/native.
# Guard against flag leakage on macOS universal builds (multiple architectures) and non-x86_64 targets (e.g. ARM64).
set(_octarine_effective_x86_arch "${OCTARINE_X86_ARCH}")
if (OCTARINE_NATIVE_ARCH)
    set(_octarine_effective_x86_arch "native")
endif ()
if (NOT _octarine_effective_x86_arch MATCHES "^(v2|v3|native)$")
    message(FATAL_ERROR "OCTARINE_X86_ARCH must be v2, v3, or native (got '${OCTARINE_X86_ARCH}')")
endif ()

set(_octarine_osx_universal OFF)
if (APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES _osx_arch_count)
    if (_osx_arch_count GREATER 1)
        set(_octarine_osx_universal ON)
    endif ()
endif ()

set(_octarine_is_x86_64 OFF)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(_octarine_is_x86_64 ON)
endif ()
if (APPLE AND CMAKE_OSX_ARCHITECTURES AND NOT _octarine_osx_universal)
    if (NOT CMAKE_OSX_ARCHITECTURES MATCHES "^(x86_64|AMD64|amd64)$")
        set(_octarine_is_x86_64 OFF)
    endif ()
endif ()

set(OCTARINE_ARCH_FLAG "")
if (NOT _octarine_osx_universal AND _octarine_is_x86_64 AND NOT ANDROID)
    if (MSVC)
        if (_octarine_effective_x86_arch STREQUAL "v3")
            set(OCTARINE_ARCH_FLAG "/arch:AVX2")
        endif ()
    else ()
        if (_octarine_effective_x86_arch STREQUAL "v2")
            set(OCTARINE_ARCH_FLAG "-march=x86-64-v2")
        elseif (_octarine_effective_x86_arch STREQUAL "v3")
            set(OCTARINE_ARCH_FLAG "-march=x86-64-v3")
        elseif (_octarine_effective_x86_arch STREQUAL "native")
            set(OCTARINE_ARCH_FLAG "-march=native")
        endif ()
    endif ()
endif ()

# Work around GCC 15.0–15.2 x86_64 AVX2+FMA SLP tree-vectorizer register-aliasing bug (fixed in GCC 15.3).
set(OCTARINE_COMPILER_WORKAROUND_FLAGS "")
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
    AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "15.0"
    AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS "15.3"
    AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    list(APPEND OCTARINE_COMPILER_WORKAROUND_FLAGS -fno-tree-slp-vectorize)
    message(STATUS "Octarine: enabling -fno-tree-slp-vectorize workaround for GCC ${CMAKE_CXX_COMPILER_VERSION} (< 15.3)")
endif ()

# Link-Time Optimization (LTO / IPO) for non-Debug configurations
if (OCTARINE_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT OCTARINE_IPO_SUPPORTED OUTPUT OCTARINE_IPO_ERROR)
    if (OCTARINE_IPO_SUPPORTED)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL ON)

        # ThinLTO incremental cache directory for sub-second re-links
        if (APPLE)
            add_link_options($<$<NOT:$<CONFIG:Debug>>:-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto.cache>)
        elseif (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            add_link_options($<$<NOT:$<CONFIG:Debug>>:-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/lto.cache>)
        endif ()
    endif ()
endif ()

# Sanitizers (GCC/Clang only)
if (NOT OCTARINE_SANITIZE STREQUAL "OFF")
    if (NOT (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
        message(FATAL_ERROR "OCTARINE_SANITIZE requires GCC or Clang (got ${CMAKE_CXX_COMPILER_ID})")
    endif ()
    if (OCTARINE_SANITIZE STREQUAL "asan")
        set(OCTARINE_SANITIZE_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
    elseif (OCTARINE_SANITIZE STREQUAL "tsan")
        set(OCTARINE_SANITIZE_FLAGS -fsanitize=thread -fno-omit-frame-pointer)
    else ()
        message(FATAL_ERROR "OCTARINE_SANITIZE must be OFF, asan, or tsan (got ${OCTARINE_SANITIZE})")
    endif ()
    add_compile_options(${OCTARINE_SANITIZE_FLAGS})
    add_link_options(${OCTARINE_SANITIZE_FLAGS})
    message(STATUS "Octarine: sanitizers ENABLED (${OCTARINE_SANITIZE})")
endif ()

# libFuzzer + ASan + UBSan instrumentation (opt-in; requires LLVM Clang with libFuzzer)
if (OCTARINE_BUILD_FUZZERS)
    if (NOT OCTARINE_SANITIZE STREQUAL "OFF")
        message(FATAL_ERROR "Do not combine OCTARINE_BUILD_FUZZERS=ON with OCTARINE_SANITIZE; fuzz builds already enable ASan+UBSan.")
    endif ()
    if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
            message(FATAL_ERROR
                    "OCTARINE_BUILD_FUZZERS requires LLVM Clang with libFuzzer (Apple Clang does not ship libFuzzer). "
                    "Install Homebrew LLVM (`brew install llvm`) and configure with `--preset clang-fuzz` "
                    "or pass -DCMAKE_C_COMPILER=$(brew --prefix llvm)/bin/clang -DCMAKE_CXX_COMPILER=$(brew --prefix llvm)/bin/clang++.")
        else ()
            message(FATAL_ERROR "OCTARINE_BUILD_FUZZERS requires LLVM Clang with libFuzzer (got ${CMAKE_CXX_COMPILER_ID})")
        endif ()
    endif ()
    # Instrument engine libraries for coverage-guided fuzzing without linking libFuzzer's main().
    # Individual fuzz executables add -fsanitize=fuzzer via octarine_add_fuzz_target().
    set(OCTARINE_FUZZ_COMPILE_FLAGS -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -g -O1)
    set(OCTARINE_FUZZ_LINK_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
    add_compile_options(${OCTARINE_FUZZ_COMPILE_FLAGS})
    add_link_options(${OCTARINE_FUZZ_LINK_FLAGS})
    message(STATUS "Octarine: libFuzzer + ASan + UBSan instrumentation ENABLED")
endif ()

# Source-based Code Coverage (Clang/GCC)
if (OCTARINE_ENABLE_COVERAGE)
    if (NOT (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU"))
        message(FATAL_ERROR "OCTARINE_ENABLE_COVERAGE requires Clang or GCC (got ${CMAKE_CXX_COMPILER_ID})")
    endif ()
    if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
        set(OCTARINE_COVERAGE_FLAGS -fprofile-instr-generate -fcoverage-mapping)
    else ()
        set(OCTARINE_COVERAGE_FLAGS --coverage -fprofile-arcs -ftest-coverage)
    endif ()
    add_compile_options(${OCTARINE_COVERAGE_FLAGS})
    add_link_options(${OCTARINE_COVERAGE_FLAGS})
    message(STATUS "Octarine: code coverage ENABLED")
endif ()

# Force OCTARINE_ENABLE_PROFILING and OCTARINE_ENABLE_ALLOC_TRACKING OFF in shipped/release/sanitizer builds.
if (OCTARINE_ENABLE_PROFILING AND OCTARINE_SHIPPED)
    message(WARNING "Octarine: forcing OCTARINE_ENABLE_PROFILING=OFF in shipped builds.")
    set(OCTARINE_ENABLE_PROFILING OFF CACHE BOOL "Forced OFF in shipped builds" FORCE)
endif ()
get_filename_component(_octarine_binary_dir_name "${CMAKE_BINARY_DIR}" NAME)
if (OCTARINE_ENABLE_ALLOC_TRACKING)
    if (OCTARINE_SHIPPED)
        message(WARNING "Octarine: forcing OCTARINE_ENABLE_ALLOC_TRACKING=OFF in shipped builds.")
        set(OCTARINE_ENABLE_ALLOC_TRACKING OFF CACHE BOOL "Forced OFF in shipped builds" FORCE)
    elseif (NOT OCTARINE_SANITIZE STREQUAL "OFF" OR OCTARINE_BUILD_FUZZERS)
        message(WARNING "Octarine: forcing OCTARINE_ENABLE_ALLOC_TRACKING=OFF when sanitizers or fuzzers are enabled.")
        set(OCTARINE_ENABLE_ALLOC_TRACKING OFF CACHE BOOL "Forced OFF with sanitizers/fuzzers" FORCE)
    elseif (OCTARINE_DISALLOW_ALLOC_TRACKING
            OR _octarine_binary_dir_name STREQUAL "player-release"
            OR _octarine_binary_dir_name STREQUAL "ship-release"
            OR _octarine_binary_dir_name STREQUAL "ship-mac-universal")
        message(WARNING "Octarine: forcing OCTARINE_ENABLE_ALLOC_TRACKING=OFF for release/ship preset '${_octarine_binary_dir_name}'.")
        set(OCTARINE_ENABLE_ALLOC_TRACKING OFF CACHE BOOL "Forced OFF for release/ship presets" FORCE)
    endif ()
endif ()

# Opt-in frame pointers for external CPU profilers (sample/xctrace/perf). Defaults OFF; ship-release untouched.
set(OCTARINE_FRAME_POINTER_FLAGS "")
if (OCTARINE_FRAME_POINTERS AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    include(CheckCXXCompilerFlag)
    list(APPEND OCTARINE_FRAME_POINTER_FLAGS -fno-omit-frame-pointer)
    check_cxx_compiler_flag("-mno-omit-leaf-frame-pointer" OCTARINE_HAS_NO_OMIT_LEAF_FP)
    if (OCTARINE_HAS_NO_OMIT_LEAF_FP)
        list(APPEND OCTARINE_FRAME_POINTER_FLAGS -mno-omit-leaf-frame-pointer)
    endif ()
endif ()

# Status summary
message(STATUS "Octarine: default log level = ${_octarine_default_log_level}")
if (OCTARINE_ENABLE_PROFILING)
    message(STATUS "Octarine: Profiling ENABLED")
endif ()
if (OCTARINE_FRAME_POINTERS AND OCTARINE_FRAME_POINTER_FLAGS)
    message(STATUS "Octarine: Frame pointers ENABLED (${OCTARINE_FRAME_POINTER_FLAGS})")
endif ()
if (OCTARINE_ENABLE_ALLOC_TRACKING)
    message(STATUS "Octarine: Frame allocation tracking ENABLED (runtime opt-in via OCTARINE_ALLOC_TRACE=1)")
endif ()
if (OCTARINE_WITH_IMGUI)
    message(STATUS "Octarine: ImGui Debug UI ENABLED")
endif ()
if (OCTARINE_SHIPPED)
    message(STATUS "Octarine: SHIPPED build — asset catalog loads baked manifest (no scan)")
endif ()
if (OCTARINE_GENERATE_SYMBOLS)
    message(STATUS "Octarine: Pre-strip symbol generation ENABLED")
endif ()

# =============================================================================
# Dependencies
# =============================================================================

find_package(glm CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(SDL3 CONFIG REQUIRED)
find_package(SDL3_image CONFIG REQUIRED)
find_package(SDL3_ttf CONFIG REQUIRED)
find_package(SDL3_mixer CONFIG REQUIRED)
find_package(Lua REQUIRED)
find_package(sol2 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

if (OCTARINE_WITH_IMGUI)
    find_package(imgui CONFIG REQUIRED)
    find_package(sol2_ImGui_Bindings CONFIG REQUIRED)
    if (TARGET sol2-imgui-bindings::sol2-imgui-bindings)
        target_link_libraries(sol2-imgui-bindings::sol2-imgui-bindings INTERFACE ${LUA_LIBRARIES})
    endif ()
endif ()

# Standard compiler flags and warning configurations
include(cmake/octarine_library.cmake)

# =============================================================================
# Cross-Platform Shader Compilation Helper (Host-Only CLI with Prebuilt Fallback)
# =============================================================================
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/OctarineShaders.cmake")
octarine_compile_shaders(
    TARGET octarine_shaders
    SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/palette_flash.slang"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pixel_outline.slang"
    OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
    SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}"
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/lib"
)

# =============================================================================
# Engine Libraries
# =============================================================================

# Builds layered static libraries: octarine_{core,assets,renderer,lua,systems,engine}
add_subdirectory(src)

# =============================================================================
# Primary Artifact: OctarineEngine
# =============================================================================

# On Android, SDLActivity dlopens libmain.so and calls SDL_main. Everywhere else it is the OctarineEngine executable.
if (ANDROID)
    add_library(${PROJECT_NAME} SHARED src/Main.cpp)
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME main)
else ()
    add_executable(${PROJECT_NAME} src/Main.cpp)
    if (WIN32)
        target_sources(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows/octarine.manifest")
        if (NOT OCTARINE_PACKAGE_PROJECT)
            target_sources(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/General/Icons/octarine_icon.rc")
        endif ()
    endif ()
endif ()

set_target_properties(${PROJECT_NAME} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
)

target_link_libraries(${PROJECT_NAME} PRIVATE octarine_engine)

if (OCTARINE_ENABLE_ALLOC_TRACKING)
    # Link FrameAllocTracker.cpp directly into the OctarineEngine executable (never into octarine_core)
    # so global operator new/delete overrides stay isolated from standalone test/benchmark binaries.
    target_sources(${PROJECT_NAME} PRIVATE src/General/FrameAllocTracker.cpp)
    target_compile_definitions(${PROJECT_NAME} PRIVATE OCTARINE_ALLOC_TRACKING=1)
    target_compile_definitions(octarine_core PUBLIC OCTARINE_ALLOC_TRACKING=1)
    if (TARGET octarine_pch_anchor)
        target_compile_definitions(octarine_pch_anchor PUBLIC OCTARINE_ALLOC_TRACKING=1)
    endif ()
    if (TARGET octarine_pch_anchor_os)
        target_compile_definitions(octarine_pch_anchor_os PUBLIC OCTARINE_ALLOC_TRACKING=1)
    endif ()
endif ()

if (ANDROID)
    target_link_libraries(${PROJECT_NAME} PRIVATE android log)
endif ()

# Target compiler and linker flags
if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
            /W4 /permissive- /MP /bigobj
            /w14242 /w14244 /w14254 /w44456 /w44457 /w44458 /w44459 /wd4201 /wd5321
    )
    if (OCTARINE_WARNINGS_AS_ERRORS)
        target_compile_options(${PROJECT_NAME} PRIVATE /WX)
    else ()
        target_compile_options(${PROJECT_NAME} PRIVATE $<IF:$<CONFIG:Debug>,,-WX>)
    endif ()
    target_compile_options(${PROJECT_NAME} PRIVATE /fp:precise)
    if (OCTARINE_ARCH_FLAG)
        target_compile_options(${PROJECT_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
    endif ()
    if (OCTARINE_GENERATE_SYMBOLS)
        target_compile_options(${PROJECT_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:/Z7>)
        target_link_options(${PROJECT_NAME} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:/DEBUG>
                $<$<NOT:$<CONFIG:Debug>>:/OPT:REF>
                $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>
                $<$<NOT:$<CONFIG:Debug>>:/PDBALTPATH:%_PDB%>
        )
    endif ()
else ()
    target_compile_options(${PROJECT_NAME} PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wfatal-errors
    )
    if (OCTARINE_WARNINGS_AS_ERRORS)
        target_compile_options(${PROJECT_NAME} PRIVATE -Werror)
    else ()
        target_compile_options(${PROJECT_NAME} PRIVATE $<IF:$<CONFIG:Debug>,,-Werror>)
    endif ()
    target_compile_options(${PROJECT_NAME} PRIVATE
            -ffp-contract=off
            $<$<NOT:$<CONFIG:Debug>>:-fno-math-errno>
            $<$<NOT:$<CONFIG:Debug>>:-fno-trapping-math>
    )
    if (NOT ANDROID)
        if (OCTARINE_ARCH_FLAG)
            target_compile_options(${PROJECT_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
        endif ()
        if (OCTARINE_COMPILER_WORKAROUND_FLAGS)
            target_compile_options(${PROJECT_NAME} PRIVATE "$<$<NOT:$<CONFIG:Debug>>:${OCTARINE_COMPILER_WORKAROUND_FLAGS}>")
        endif ()
    endif ()
    target_compile_options(${PROJECT_NAME} PRIVATE
            $<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>
            $<$<NOT:$<CONFIG:Debug>>:-fdata-sections>
            $<$<NOT:$<CONFIG:Debug>>:-fvisibility=hidden>
            $<$<NOT:$<CONFIG:Debug>>:-fvisibility-inlines-hidden>
    )
    if (OCTARINE_FRAME_POINTER_FLAGS)
        target_compile_options(${PROJECT_NAME} PRIVATE ${OCTARINE_FRAME_POINTER_FLAGS})
    endif ()
    if (OCTARINE_GENERATE_SYMBOLS)
        if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
            target_compile_options(${PROJECT_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:-gline-tables-only>)
        else ()
            target_compile_options(${PROJECT_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:-g1>)
        endif ()
    endif ()
    if (APPLE)
        target_link_options(${PROJECT_NAME} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:-Wl,-dead_strip>
        )
        if (OCTARINE_GENERATE_SYMBOLS)
            if (OCTARINE_IPO_SUPPORTED)
                target_link_options(${PROJECT_NAME} PRIVATE
                        $<$<NOT:$<CONFIG:Debug>>:-Wl,-object_path_lto,${CMAKE_BINARY_DIR}/lto.objects>
                )
            endif ()
        else ()
            if (OCTARINE_IPO_SUPPORTED)
                target_link_options(${PROJECT_NAME} PRIVATE
                        $<$<CONFIG:RelWithDebInfo>:-Wl,-object_path_lto,${CMAKE_BINARY_DIR}/lto.objects>
                )
            endif ()
            target_link_options(${PROJECT_NAME} PRIVATE
                    $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Wl,-x>
            )
        endif ()
    else ()
        target_link_options(${PROJECT_NAME} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections>
        )
        if (OCTARINE_GENERATE_SYMBOLS)
            target_link_options(${PROJECT_NAME} PRIVATE
                    $<$<NOT:$<CONFIG:Debug>>:-Wl,--build-id=sha1>
            )
        else ()
            target_link_options(${PROJECT_NAME} PRIVATE
                    $<$<CONFIG:RelWithDebInfo>:-Wl,--build-id=sha1>
                    $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-s>
            )
        endif ()
    endif ()
endif ()

# =============================================================================
# Installation & Packaging
# =============================================================================

# Standard installation rules (skipped when packaging a project)
if (NOT OCTARINE_PACKAGE_PROJECT AND NOT ANDROID)
    install(TARGETS ${PROJECT_NAME}
            RUNTIME DESTINATION bin
            LIBRARY DESTINATION lib
            ARCHIVE DESTINATION lib
    )
endif ()

# Standalone game packaging via CPack
if (OCTARINE_PACKAGE_PROJECT AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/OctarinePackage.cmake)
    octarine_package(${PROJECT_NAME} PROJECT "${OCTARINE_PACKAGE_PROJECT}" NAME "${PROJECT_NAME}")
endif ()

# =============================================================================
# Code Quality & Formatting
# =============================================================================

find_program(CLANG_TIDY_EXE NAMES clang-tidy-18 clang-tidy)
find_program(RUN_CLANG_TIDY_EXE NAMES run-clang-tidy-18 run-clang-tidy)

set(_game_module_tidy_args "")
if (TARGET octarine_game_module AND OCTARINE_GAME_MODULE_DIR)
    get_filename_component(_game_module_parent "${OCTARINE_GAME_MODULE_DIR}/.." ABSOLUTE)
    if (EXISTS "${OCTARINE_GAME_MODULE_DIR}/.clang-tidy")
        list(APPEND _game_module_tidy_args "--config-file=${OCTARINE_GAME_MODULE_DIR}/.clang-tidy")
    elseif (EXISTS "${_game_module_parent}/.clang-tidy")
        list(APPEND _game_module_tidy_args "--config-file=${_game_module_parent}/.clang-tidy")
    else ()
        list(APPEND _game_module_tidy_args
                "--config-file=${CMAKE_CURRENT_SOURCE_DIR}/.clang-tidy"
                "--header-filter=(src|native|examples)/.*")
    endif ()
endif ()

if (OCTARINE_ENABLE_LINTING)
    if (CLANG_TIDY_EXE)
        foreach (_tgt octarine_log octarine_core octarine_assets octarine_renderer octarine_lua_hot octarine_lua
                octarine_systems octarine_engine octarine_game_module ${PROJECT_NAME})
            if (TARGET ${_tgt})
                if (_tgt STREQUAL "octarine_game_module")
                    set(_game_module_tidy "${CLANG_TIDY_EXE}" ${_game_module_tidy_args})
                    set_target_properties(${_tgt} PROPERTIES CXX_CLANG_TIDY "${_game_module_tidy}")
                else ()
                    set_target_properties(${_tgt} PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
                endif ()
            endif ()
        endforeach ()
        message(STATUS "Octarine: clang-tidy ENABLED (reading from .clang-tidy)")
    else ()
        message(WARNING "Octarine: Linting enabled but clang-tidy executable not found!")
    endif ()
endif ()

if (CLANG_TIDY_EXE)
    file(GLOB_RECURSE _octarine_lint_engine_sources CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    )
    if (OCTARINE_ENABLE_TESTS)
        file(GLOB _octarine_lint_test_sources CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
        )
        list(APPEND _octarine_lint_engine_sources ${_octarine_lint_test_sources})
    endif ()

    set(_octarine_lint_commands "")
    if (RUN_CLANG_TIDY_EXE)
        set(_engine_lint_regex "^${CMAKE_CURRENT_SOURCE_DIR}/src/")
        if (OCTARINE_ENABLE_TESTS)
            set(_engine_lint_regex "^${CMAKE_CURRENT_SOURCE_DIR}/(src|tests)/")
        endif ()
        list(APPEND _octarine_lint_commands
                COMMAND "${RUN_CLANG_TIDY_EXE}" -clang-tidy-binary "${CLANG_TIDY_EXE}"
                        -p "${CMAKE_BINARY_DIR}" -quiet "${_engine_lint_regex}"
        )
    else ()
        list(APPEND _octarine_lint_commands
                COMMAND "${CLANG_TIDY_EXE}" -p "${CMAKE_BINARY_DIR}" --quiet ${_octarine_lint_engine_sources}
        )
    endif ()

    if (TARGET octarine_game_module AND OCTARINE_GAME_MODULE_DIR)
        file(GLOB_RECURSE _octarine_lint_module_sources CONFIGURE_DEPENDS
                "${OCTARINE_GAME_MODULE_DIR}/*.cpp"
        )
        if (_octarine_lint_module_sources)
            list(APPEND _octarine_lint_commands
                    COMMAND "${CLANG_TIDY_EXE}" -p "${CMAKE_BINARY_DIR}" --quiet
                            ${_game_module_tidy_args} ${_octarine_lint_module_sources}
            )
        endif ()
    endif ()

    add_custom_target(octarine_lint
            ${_octarine_lint_commands}
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            COMMENT "Running standalone clang-tidy over engine (and configured octarine_game_module) sources"
            USES_TERMINAL
    )
    message(STATUS "Octarine: octarine_lint target ADDED (${CLANG_TIDY_EXE})")
endif ()

find_program(CLANG_FORMAT_EXE NAMES "clang-format")
if (CLANG_FORMAT_EXE)
    file(GLOB_RECURSE FORMAT_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/octarine-shaderc/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/octarine-shaderc/src/*.h"
    )
    add_custom_target(format
            COMMAND ${CLANG_FORMAT_EXE} -i -style=file ${FORMAT_SOURCES}
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            COMMENT "Formatting source code with clang-format"
    )
    message(STATUS "Octarine: clang-format target ADDED")
endif ()

# =============================================================================
# Benchmarks
# =============================================================================

if (OCTARINE_ENABLE_BENCHMARKS)
    find_package(benchmark CONFIG REQUIRED)

    add_executable(OctarineBenchmarks
            tests/benchmarks/AssetPakBenchmark.cpp
            tests/benchmarks/BenchMain.cpp
            tests/benchmarks/BenchAllocTracker.cpp
            tests/benchmarks/BenchHwCounters.cpp
            tests/benchmarks/CorePipelineFrameBenchmark.cpp
            tests/benchmarks/EcsCoreBenchmark.cpp
            tests/benchmarks/EntityPoolBenchmark.cpp
            tests/benchmarks/KDTreeCollisionSystemBenchmark.cpp
            tests/benchmarks/LuaBridgeBenchmark.cpp
            tests/benchmarks/ParticleSystemBenchmark.cpp
            tests/benchmarks/RenderBatchBenchmark.cpp
            tests/benchmarks/SpatialAudioBenchmark.cpp
            tests/benchmarks/TextCacheBenchmark.cpp
            tests/benchmarks/TilemapBenchmark.cpp
            tests/benchmarks/UIBenchmark.cpp
    )
    target_include_directories(OctarineBenchmarks PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/benchmarks")
    if (TARGET octarine_game_module AND EXISTS "${OCTARINE_GAME_MODULE_DIR}/benchmarks/CMakeLists.txt")
        add_subdirectory("${OCTARINE_GAME_MODULE_DIR}/benchmarks" GameModuleBenchmarks)
    endif ()
    set_target_properties(OctarineBenchmarks PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )

    # octarine_engine (not just core) so the Sys/Pipeline/Frame tiers can drive the real gameplay
    # systems and engine_bootstrap::RegisterSimulationSystems headlessly.
    target_link_libraries(OctarineBenchmarks PRIVATE
            octarine_engine
            benchmark::benchmark
            $<IF:$<TARGET_EXISTS:SDL3_mixer::SDL3_mixer>,SDL3_mixer::SDL3_mixer,SDL3_mixer::SDL3_mixer-static>
    )
    set_source_files_properties(tests/benchmarks/BenchMain.cpp PROPERTIES
            COMPILE_DEFINITIONS "OCTARINE_BENCH_BUILD_TYPE=\"$<IF:$<CONFIG:>,${CMAKE_BUILD_TYPE},$<CONFIG>>\""
            SKIP_PRECOMPILE_HEADERS ON)
    if (OCTARINE_ENABLE_PCH AND NOT OCTARINE_ENABLE_LINTING)
        target_precompile_headers(OctarineBenchmarks PRIVATE "${PROJECT_SOURCE_DIR}/src/General/OctarinePch.h")
    endif ()

    if (MSVC)
        target_compile_options(OctarineBenchmarks PRIVATE /W4 /permissive- /bigobj)
        if (NOT CMAKE_GENERATOR MATCHES "Ninja")
            target_compile_options(OctarineBenchmarks PRIVATE /MP)
        endif ()
        target_compile_options(OctarineBenchmarks PRIVATE
                /fp:precise
                $<IF:$<CONFIG:Debug>,,-WX>
        )
        if (OCTARINE_ARCH_FLAG)
            target_compile_options(OctarineBenchmarks PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
        endif ()
        if (OCTARINE_GENERATE_SYMBOLS)
            target_compile_options(OctarineBenchmarks PRIVATE $<$<NOT:$<CONFIG:Debug>>:/Z7>)
            target_link_options(OctarineBenchmarks PRIVATE
                    $<$<NOT:$<CONFIG:Debug>>:/DEBUG>
                    $<$<NOT:$<CONFIG:Debug>>:/OPT:REF>
                    $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>
                    $<$<NOT:$<CONFIG:Debug>>:/PDBALTPATH:%_PDB%>
            )
        endif ()
    else ()
        target_compile_options(OctarineBenchmarks PRIVATE -Wall -Wextra -Wpedantic)
        target_compile_options(OctarineBenchmarks PRIVATE
                -ffp-contract=off
                $<$<NOT:$<CONFIG:Debug>>:-Werror>
                $<$<NOT:$<CONFIG:Debug>>:-fno-math-errno>
                $<$<NOT:$<CONFIG:Debug>>:-fno-trapping-math>
                $<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>
                $<$<NOT:$<CONFIG:Debug>>:-fdata-sections>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility=hidden>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility-inlines-hidden>
        )
        if (OCTARINE_FRAME_POINTER_FLAGS)
            target_compile_options(OctarineBenchmarks PRIVATE ${OCTARINE_FRAME_POINTER_FLAGS})
        endif ()
        if (OCTARINE_GENERATE_SYMBOLS)
            if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
                target_compile_options(OctarineBenchmarks PRIVATE $<$<NOT:$<CONFIG:Debug>>:-gline-tables-only>)
            else ()
                target_compile_options(OctarineBenchmarks PRIVATE $<$<NOT:$<CONFIG:Debug>>:-g1>)
            endif ()
        endif ()
        if (OCTARINE_ARCH_FLAG)
            target_compile_options(OctarineBenchmarks PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
        endif ()
        if (OCTARINE_COMPILER_WORKAROUND_FLAGS)
            target_compile_options(OctarineBenchmarks PRIVATE "$<$<NOT:$<CONFIG:Debug>>:${OCTARINE_COMPILER_WORKAROUND_FLAGS}>")
        endif ()
        if (APPLE)
            if (OCTARINE_IPO_SUPPORTED)
                target_link_options(OctarineBenchmarks PRIVATE
                        $<$<NOT:$<CONFIG:Debug>>:-Wl,-object_path_lto,${CMAKE_BINARY_DIR}/lto.benchmarks.objects>
                )
            endif ()
        else ()
            if (OCTARINE_GENERATE_SYMBOLS)
                target_link_options(OctarineBenchmarks PRIVATE
                        $<$<NOT:$<CONFIG:Debug>>:-Wl,--build-id=sha1>
                )
            else ()
                target_link_options(OctarineBenchmarks PRIVATE
                        $<$<CONFIG:RelWithDebInfo>:-Wl,--build-id=sha1>
                )
            endif ()
        endif ()
    endif ()

    message(STATUS "Octarine: Benchmarks ENABLED")
endif ()

# =============================================================================
# Tests & Fuzzers
# =============================================================================

if ((OCTARINE_ENABLE_TESTS OR OCTARINE_BUILD_FUZZERS) AND NOT TARGET octarine_shaderc_core)
    # Build octarine_shaderc_core (Reflector + vendored SPIRV-Reflect) for unit tests and fuzzers.
    # Never linked into OctarineEngine so shipped binaries keep zero runtime shader compiler deps.
    set(OCTARINE_SHADERC_BUILD_CLI OFF CACHE BOOL "Skip CLI in engine test/fuzz subbuild" FORCE)
    add_subdirectory(tools/octarine-shaderc)
endif ()

if (OCTARINE_ENABLE_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif ()

if (OCTARINE_BUILD_FUZZERS)
    add_subdirectory(tests/fuzz)
endif ()

# =============================================================================
# Documentation
# =============================================================================

find_package(Doxygen)
if (DOXYGEN_FOUND)
    set(DOXYGEN_PROJECT_NAME "${PROJECT_NAME}")
    set(DOXYGEN_PROJECT_NUMBER "${PROJECT_VERSION}")
    set(DOXYGEN_PROJECT_BRIEF "${PROJECT_DESCRIPTION}")
    set(DOXYGEN_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/docs")
    set(DOXYGEN_GENERATE_HTML YES)
    set(DOXYGEN_GENERATE_LATEX NO)
    set(DOXYGEN_RECURSIVE YES)
    
    # Extract all classes/methods even if undocumented
    set(DOXYGEN_EXTRACT_ALL YES)
    set(DOXYGEN_WARN_IF_UNDOCUMENTED NO)
    
    # Apply Doxygen Awesome CSS theme
    set(DOXYGEN_GENERATE_TREEVIEW YES)
    set(DOXYGEN_HTML_EXTRA_STYLESHEET 
        "${CMAKE_CURRENT_SOURCE_DIR}/docs/theme/doxygen-awesome.css"
        "${CMAKE_CURRENT_SOURCE_DIR}/docs/theme/doxygen-awesome-sidebar-only.css"
    )
    
    set(DOXYGEN_USE_MDFILE_AS_MAINPAGE "${CMAKE_CURRENT_SOURCE_DIR}/docs/mainpage.md")
    
    doxygen_add_docs(docs
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/mainpage.md
            COMMENT "Generating API documentation with Doxygen"
    )
    message(STATUS "Octarine: Doxygen docs target ADDED")
endif ()

