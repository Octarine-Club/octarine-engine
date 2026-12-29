# =============================================================================
# Octarine Engine Test Suite
# =============================================================================

enable_testing()

function(octarine_apply_test_warnings TARGET)
    if (MSVC)
        target_compile_options(${TARGET} PRIVATE /W4 /permissive- /EHsc /bigobj /wd4201 /wd5321)
        if (NOT CMAKE_GENERATOR MATCHES "Ninja")
            target_compile_options(${TARGET} PRIVATE /MP)
        endif ()
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${TARGET} PRIVATE /WX)
        else ()
            target_compile_options(${TARGET} PRIVATE $<IF:$<CONFIG:Debug>,,/WX>)
        endif ()
        target_compile_options(${TARGET} PRIVATE /fp:precise)
        if (OCTARINE_ARCH_FLAG)
            target_compile_options(${TARGET} PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
        endif ()
    else ()
        target_compile_options(${TARGET} PRIVATE -Wall -Wextra)
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${TARGET} PRIVATE -Werror)
        else ()
            target_compile_options(${TARGET} PRIVATE $<IF:$<CONFIG:Debug>,,-Werror>)
        endif ()
        target_compile_options(${TARGET} PRIVATE
                -ffp-contract=off
                $<$<NOT:$<CONFIG:Debug>>:-fno-math-errno>
                $<$<NOT:$<CONFIG:Debug>>:-fno-trapping-math>
        )
        if (NOT ANDROID)
            if (OCTARINE_ARCH_FLAG)
                target_compile_options(${TARGET} PRIVATE $<$<NOT:$<CONFIG:Debug>>:${OCTARINE_ARCH_FLAG}>)
            endif ()
            if (OCTARINE_COMPILER_WORKAROUND_FLAGS)
                target_compile_options(${TARGET} PRIVATE "$<$<NOT:$<CONFIG:Debug>>:${OCTARINE_COMPILER_WORKAROUND_FLAGS}>")
            endif ()
        endif ()
        target_compile_options(${TARGET} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:-ffunction-sections>
                $<$<NOT:$<CONFIG:Debug>>:-fdata-sections>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility=hidden>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility-inlines-hidden>
        )
    endif ()
endfunction()

function(octarine_apply_test_pch TARGET)
    if (OCTARINE_ENABLE_PCH AND NOT OCTARINE_ENABLE_LINTING AND TARGET octarine_pch_anchor)
        # Match octarine_pch_anchor's -fPIC macro environment (__PIC__=2, no __PIE__) on Linux.
        if (NOT MSVC)
            target_compile_options(${TARGET} PRIVATE -fPIC)
        endif ()
        target_precompile_headers(${TARGET} REUSE_FROM octarine_pch_anchor)
    endif ()
endfunction()

function(octarine_register_suite_test RUNNER_TARGET CTEST_NAME)
    cmake_parse_arguments(ARG "" "" "LABELS" ${ARGN})
    add_test(NAME ${CTEST_NAME} COMMAND ${RUNNER_TARGET} ${CTEST_NAME})
    if (ARG_LABELS)
        set_tests_properties(${CTEST_NAME} PROPERTIES LABELS "${ARG_LABELS}")
    endif ()
    if (OCTARINE_ENABLE_COVERAGE)
        set_tests_properties(${CTEST_NAME} PROPERTIES
                ENVIRONMENT "LLVM_PROFILE_FILE=${CMAKE_BINARY_DIR}/profraw/%p-%m.profraw")
    endif ()
endfunction()

# -----------------------------------------------------------------------------
# Legacy Standalone Test Registration Helpers (used by isolated & example tests)
# -----------------------------------------------------------------------------

function(octarine_add_test TARGET CTEST_NAME)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;DEFINES;INCLUDES;LABELS" ${ARGN})
    add_executable(${TARGET} ${ARG_SOURCES})
    if (ARG_DEFINES)
        target_compile_definitions(${TARGET} PRIVATE ${ARG_DEFINES})
    endif ()
    if (ARG_INCLUDES)
        target_include_directories(${TARGET} PRIVATE ${ARG_INCLUDES})
    endif ()
    if (ARG_LIBS)
        target_link_libraries(${TARGET} PRIVATE ${ARG_LIBS})
    endif ()
    octarine_apply_test_warnings(${TARGET})
    add_test(NAME ${CTEST_NAME} COMMAND ${TARGET})
    if (ARG_LABELS)
        set_tests_properties(${CTEST_NAME} PROPERTIES LABELS "${ARG_LABELS}")
    endif ()
    if (OCTARINE_ENABLE_COVERAGE)
        set_tests_properties(${CTEST_NAME} PROPERTIES
                ENVIRONMENT "LLVM_PROFILE_FILE=${CMAKE_BINARY_DIR}/profraw/%p-%m.profraw")
    endif ()
endfunction()

function(octarine_add_engine_test TARGET CTEST_NAME SOURCE)
    octarine_add_test(${TARGET} ${CTEST_NAME}
            SOURCES ${SOURCE}
            LIBS octarine_engine
            ${ARGN}
    )
    target_include_directories(${TARGET} PRIVATE "${PROJECT_SOURCE_DIR}/tests")
endfunction()

function(octarine_add_core_test EXE_NAME CTEST_NAME SOURCE)
    add_executable(${EXE_NAME} ${SOURCE})
    target_include_directories(${EXE_NAME} PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/libs"
            "${PROJECT_SOURCE_DIR}/tests")
    target_link_libraries(${EXE_NAME} PRIVATE octarine_core)
    octarine_apply_test_warnings(${EXE_NAME})
    add_test(NAME ${CTEST_NAME} COMMAND ${EXE_NAME})
    if (OCTARINE_ENABLE_COVERAGE)
        set_tests_properties(${CTEST_NAME} PROPERTIES
                ENVIRONMENT "LLVM_PROFILE_FILE=${CMAKE_BINARY_DIR}/profraw/%p-%m.profraw")
    endif ()
endfunction()

# -----------------------------------------------------------------------------
# Generated Test Config Header (avoids per-TU -D macro divergence on PCH reuse)
# -----------------------------------------------------------------------------

set(OCTARINE_ASSET_TEST_FIXTURE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/assets")
set(OCTARINE_BAKE_FIXTURE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/bake-project")
set(OCTARINE_LUA_API_SMOKE_OUTPUT "${PROJECT_SOURCE_DIR}/generated/lua_api.smoke.lua")
set(OCTARINE_LUA_API_COMPONENTS_OUTPUT "${PROJECT_SOURCE_DIR}/generated/components.json")
set(OCTARINE_LUA_API_MODULES_OUTPUT "${PROJECT_SOURCE_DIR}/generated/modules.json")
if (TARGET octarine_game_module)
    set(OCTARINE_HAS_GAME_MODULE 1)
else ()
    unset(OCTARINE_HAS_GAME_MODULE)
endif ()
configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/TestBuildConfig.h.in"
        "${CMAKE_CURRENT_BINARY_DIR}/TestBuildConfig.h"
        @ONLY
)

# -----------------------------------------------------------------------------
# Consolidated Core Test Runner (links octarine_core + ZLIB)
# -----------------------------------------------------------------------------

set(OCTARINE_CORE_TEST_FILES
        EcsRegistryTest.cpp
        EcsHierarchyTest.cpp
        CommandBufferTest.cpp
        EcsPropertyFuzzTest.cpp
        EcsFuzzRegressionTest.cpp
        SystemLogicTest.cpp
        CollisionResponseTest.cpp
        KDTreeCollisionSystemTest.cpp
        StateInspectorTest.cpp
        GoldenPathIntegrationTest.cpp
        SimulationFuzzTest.cpp
        ScenarioRunnerTest.cpp
        EventBusTest.cpp
        AssetRefcounterTest.cpp
        ProjectIniTest.cpp
        SaveEnvelopeTest.cpp
        SaveStoreTest.cpp
        FileWatcherTest.cpp
        LoggerTest.cpp
        InstanceLockTest.cpp
        CrashHandlerTest.cpp
        ZipWriterTest.cpp
        DiagnosticBundleTest.cpp
)

add_executable(OctarineCoreTests TestRunnerMain.cpp ${OCTARINE_CORE_TEST_FILES})
target_include_directories(OctarineCoreTests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${PROJECT_SOURCE_DIR}/libs"
        "${PROJECT_SOURCE_DIR}/tests"
)
target_link_libraries(OctarineCoreTests PRIVATE octarine_core ZLIB::ZLIB)
octarine_apply_test_warnings(OctarineCoreTests)
octarine_apply_test_pch(OctarineCoreTests)

foreach (_src IN LISTS OCTARINE_CORE_TEST_FILES)
    get_filename_component(_suite "${_src}" NAME_WE)
    octarine_register_suite_test(OctarineCoreTests ${_suite})
endforeach ()

# -----------------------------------------------------------------------------
# Consolidated Engine Test Runner (links octarine_engine)
# -----------------------------------------------------------------------------

set(OCTARINE_ENGINE_TEST_FILES
        GameplaySystemsTest.cpp
        FrameLoopTimingTest.cpp
        AudioSystemsTest.cpp
        InputSystemTest.cpp
        InputRecorderTest.cpp
        ParticleSystemTest.cpp
        ParticleWorldV2Test.cpp
        ParticleRenderFuzzRegressionTest.cpp
        LayoutInvariantsTest.cpp
        RenderQueueStatsTest.cpp
        CryptoTest.cpp
        AssetPipelineTest.cpp
        AssetPakTest.cpp
        AssetStoreTest.cpp
        SceneSwapStressTest.cpp
        LuaApiSmokeTest.cpp
        LuaBehaviorTest.cpp
        LuaBindingsFuzzRegressionTest.cpp
        LuaEntityLoaderFastPathTest.cpp
        LuaModulesTest.cpp
        LuaTableSerializerTest.cpp
        ParserRobustnessTest.cpp
        LdtkParsersFuzzRegressionTest.cpp
        LdtkAndSettingsFuzzRegressionTest.cpp
        HotReloadTest.cpp
        FileSandboxTest.cpp
        UserSettingsTest.cpp
        Utf8PathTest.cpp
        GameBakeTest.cpp
        GameBakeExcludeTest.cpp
        RenderQueueTest.cpp
        GpuRenderStateTest.cpp
        GpuPerfToolingTest.cpp
        ShaderPipelineTest.cpp
        TilemapSystemTest.cpp
        UILayoutTest.cpp
        UIWidgetsTest.cpp
        FontFallbackUtf8Test.cpp
        DebugMenuRegistryTest.cpp
        DebugThemeTest.cpp
        EngineIconTest.cpp
        CoreMathFuzzRegressionTest.cpp
        UIGlyphMetricsFuzzRegressionTest.cpp
        MaterialPlanFuzzRegressionTest.cpp
        SubsystemsFuzzRegressionTest.cpp
)
if (NOT OCTARINE_SHIPPED)
    list(APPEND OCTARINE_ENGINE_TEST_FILES
            DevListenServerTest.cpp
            ParticleStudioTest.cpp
    )
endif ()

add_executable(OctarineEngineTests TestRunnerMain.cpp ${OCTARINE_ENGINE_TEST_FILES})
if (WIN32)
    target_sources(OctarineEngineTests PRIVATE "${PROJECT_SOURCE_DIR}/cmake/windows/octarine.manifest")
endif ()
target_include_directories(OctarineEngineTests PRIVATE
        "${PROJECT_SOURCE_DIR}/tests"
        "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(OctarineEngineTests PRIVATE octarine_engine)
octarine_apply_test_warnings(OctarineEngineTests)
octarine_apply_test_pch(OctarineEngineTests)

foreach (_src IN LISTS OCTARINE_ENGINE_TEST_FILES)
    get_filename_component(_suite "${_src}" NAME_WE)
    octarine_register_suite_test(OctarineEngineTests ${_suite})
endforeach ()

# -----------------------------------------------------------------------------
# Intentionally Standalone Tests (global operator new / shipped ODR isolation)
# -----------------------------------------------------------------------------

octarine_add_engine_test(OctarineZeroAllocFrameTest ZeroAllocFrameTest ZeroAllocFrameTest.cpp)
octarine_apply_test_pch(OctarineZeroAllocFrameTest)

# Standalone profiling/tracing test target: compiles with OCTARINE_PROFILING so TraceRecorder,
# PerfUtils trace routing, and multi-substep Registry timing are exercised even in default
# non-profiling builds. Compiles TraceRecorder.cpp directly when octarine_core does not provide
# profiling symbols (avoids touching src/CMakeLists.txt or duplicating symbols when profiling is ON).
get_target_property(_octarine_core_srcs octarine_core SOURCES)
set(_trace_and_timing_sources TraceAndTimingTest.cpp)
if (NOT ";${_octarine_core_srcs};" MATCHES "TraceRecorder\\.cpp" OR NOT OCTARINE_ENABLE_PROFILING)
    list(APPEND _trace_and_timing_sources "${PROJECT_SOURCE_DIR}/src/General/TraceRecorder.cpp")
endif ()
octarine_add_test(OctarineTraceAndTimingTest TraceAndTimingTest
        SOURCES ${_trace_and_timing_sources}
        DEFINES OCTARINE_PROFILING
        INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/libs" "${PROJECT_SOURCE_DIR}/tests"
        LIBS octarine_core nlohmann_json::nlohmann_json
)
if (NOT OCTARINE_ENABLE_PROFILING)
    octarine_add_test(OctarineTraceAndTimingNoProfilingTest TraceAndTimingNoProfilingTest
            SOURCES TraceAndTimingTest.cpp
            INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/libs" "${PROJECT_SOURCE_DIR}/tests"
            LIBS octarine_core
    )
endif ()

# Standalone LuaProfiler unit test: always compiles with OCTARINE_PROFILING so active profiler
# code paths are tested even in default non-profiling player-debug builds.
set(_octarine_lua_profiler_test_sources LuaProfilerTest.cpp)
if (NOT OCTARINE_ENABLE_PROFILING)
    list(APPEND _octarine_lua_profiler_test_sources "${PROJECT_SOURCE_DIR}/src/General/LuaProfiler.cpp")
else ()
    file(READ "${PROJECT_SOURCE_DIR}/src/CMakeLists.txt" _octarine_src_cmake_text)
    string(FIND "${_octarine_src_cmake_text}" "General/LuaProfiler.cpp" _octarine_lua_prof_in_core)
    if (_octarine_lua_prof_in_core EQUAL -1)
        list(APPEND _octarine_lua_profiler_test_sources "${PROJECT_SOURCE_DIR}/src/General/LuaProfiler.cpp")
    endif ()
endif ()
octarine_add_test(OctarineLuaProfilerTest LuaProfilerTest
        SOURCES ${_octarine_lua_profiler_test_sources}
        DEFINES OCTARINE_PROFILING OCTARINE_LUA_PROFILER_CORE_TEST
        INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/libs" "${PROJECT_SOURCE_DIR}/tests"
        LIBS octarine_core nlohmann_json::nlohmann_json
)

# Runtime binding & stub parity test linking octarine_engine with the build's default profiling mode.
set(_octarine_lua_profiler_stub_sources LuaProfilerTest.cpp)
if (OCTARINE_ENABLE_PROFILING AND _octarine_lua_prof_in_core EQUAL -1)
    list(APPEND _octarine_lua_profiler_stub_sources "${PROJECT_SOURCE_DIR}/src/General/LuaProfiler.cpp")
endif ()
octarine_add_test(OctarineLuaProfilerStubTest LuaProfilerStubTest
        SOURCES ${_octarine_lua_profiler_stub_sources}
        INCLUDES "${PROJECT_SOURCE_DIR}/tests"
        LIBS octarine_engine
)

# Standalone memory & frame-allocation tracker test compiling FrameAllocTracker.cpp directly
# (keeping global operator new/delete isolated from other tests). Auto-detects whether
# MemoryReport.cpp is already compiled into octarine_core to avoid duplicate symbols once
# wired into src/CMakeLists.txt.
set(_octarine_mem_alloc_test_sources
        MemoryAndAllocTest.cpp
        "${PROJECT_SOURCE_DIR}/src/General/FrameAllocTracker.cpp"
)
get_target_property(_octarine_core_sources_for_mem_test octarine_core SOURCES)
if (NOT _octarine_core_sources_for_mem_test MATCHES "General/MemoryReport\\.cpp")
    list(APPEND _octarine_mem_alloc_test_sources "${PROJECT_SOURCE_DIR}/src/General/MemoryReport.cpp")
endif ()
octarine_add_test(OctarineMemoryAndAllocTest MemoryAndAllocTest
        SOURCES ${_octarine_mem_alloc_test_sources}
        INCLUDES
            "${PROJECT_SOURCE_DIR}/tests"
            "${CMAKE_CURRENT_BINARY_DIR}"
        DEFINES
            OCTARINE_ALLOC_TRACKING=1
        LIBS
            octarine_engine
            nlohmann_json::nlohmann_json
)

# Dedicated shipped-semantics asset layer (OCTARINE_SHIPPED=ON, OCTARINE_ALLOW_LOOSE_ASSETS=OFF)
# so ShippedPakSmokeTest exercises the exact shipped OpenAssetIO / AssetCatalog / DecryptLuaBytes
# branches even when ctest runs under the player-debug or asan-ubsan presets.
set(_octarine_shipped_test_sources
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AssetCatalog.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AssetManager.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AssetPak.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AudioClipStore.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/FontStore.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/GlyphAtlas.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/TextureStore.cpp"
        "${PROJECT_SOURCE_DIR}/src/ECS/Registry.cpp"
        "${PROJECT_SOURCE_DIR}/src/Engine/EngineRuntime.cpp"
        "${PROJECT_SOURCE_DIR}/src/Game/GameConfig.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/FileSandbox.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/IniParser.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/Logger.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/LuaEscape.cpp"
        "${PROJECT_SOURCE_DIR}/src/Lua/Particles/ParticlePresetLoader.cpp"
        "${PROJECT_SOURCE_DIR}/src/Renderer/MaterialPlan.cpp"
        "${PROJECT_SOURCE_DIR}/src/Renderer/MaterialRegistry.cpp"
        "${PROJECT_SOURCE_DIR}/src/Renderer/ShaderReflection.cpp"
        "${PROJECT_SOURCE_DIR}/src/Systems/Particles/ParticleEffectDef.cpp"
        "${PROJECT_SOURCE_DIR}/src/Systems/Particles/ParticleWorld.cpp"
)
if (UNIX AND NOT APPLE AND NOT ANDROID)
    list(APPEND _octarine_shipped_test_sources "${PROJECT_SOURCE_DIR}/src/General/SDL3_Linux_Stubs.cpp")
endif ()
add_library(octarine_assets_shipped_test STATIC ${_octarine_shipped_test_sources})
set_source_files_properties("${PROJECT_SOURCE_DIR}/src/AssetManager/GlyphAtlas.cpp" PROPERTIES
        COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>"
        SKIP_PRECOMPILE_HEADERS ON)
target_include_directories(octarine_assets_shipped_test PUBLIC
        "${PROJECT_SOURCE_DIR}/src"
        "${PROJECT_SOURCE_DIR}/libs"
)
target_include_directories(octarine_assets_shipped_test PRIVATE "${PROJECT_SOURCE_DIR}/libs/stb")
target_compile_definitions(octarine_assets_shipped_test PUBLIC
        GLM_FORCE_INTRINSICS
        SOL_ALL_SAFETIES_ON=1
        SOL_NO_CHECK_NUMBER_PRECISION=1
        OCTARINE_SHIPPED
        OCTARINE_PROTECT_SCRIPTS
)
if (OCTARINE_PACKAGE_KEY)
    target_compile_definitions(octarine_assets_shipped_test PRIVATE
            OCTARINE_PACKAGE_KEY="${OCTARINE_PACKAGE_KEY}")
endif ()
if (MSVC)
    target_compile_options(octarine_assets_shipped_test PUBLIC /UOCTARINE_ALLOW_LOOSE_ASSETS)
else ()
    target_compile_options(octarine_assets_shipped_test PUBLIC -UOCTARINE_ALLOW_LOOSE_ASSETS)
endif ()
target_link_libraries(octarine_assets_shipped_test PUBLIC
        glm::glm
        SDL3::SDL3
        sol2::sol2
        ${LUA_LIBRARIES}
        Threads::Threads
        SDL3_ttf::SDL3_ttf
        $<IF:$<TARGET_EXISTS:SDL3_mixer::SDL3_mixer>,SDL3_mixer::SDL3_mixer,SDL3_mixer::SDL3_mixer-static>
        $<IF:$<TARGET_EXISTS:SDL3_image::SDL3_image-shared>,SDL3_image::SDL3_image-shared,SDL3_image::SDL3_image-static>
)
target_link_libraries(octarine_assets_shipped_test PRIVATE spdlog::spdlog nlohmann_json::nlohmann_json)

octarine_add_test(OctarineShippedPakSmokeTest ShippedPakSmokeTest
        SOURCES ShippedPakSmokeTest.cpp
        INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
        LIBS octarine_assets_shipped_test
)

if (NOT ANDROID AND NOT OCTARINE_SHIPPED)
    add_test(NAME HeadlessMissingProjectExitsFast
            COMMAND $<TARGET_FILE:${PROJECT_NAME}> --headless "${CMAKE_CURRENT_BINARY_DIR}/nonexistent_project_dir_xyz"
    )
    set_tests_properties(HeadlessMissingProjectExitsFast PROPERTIES
            WILL_FAIL TRUE
            TIMEOUT 5
    )
endif ()

# -----------------------------------------------------------------------------
# Optional Downstream Game Module Tests + Unified Meta-Target
# -----------------------------------------------------------------------------

set(_octarine_all_test_targets
        OctarineCoreTests
        OctarineEngineTests
        OctarineZeroAllocFrameTest
        OctarineTraceAndTimingTest
        OctarineLuaProfilerTest
        OctarineLuaProfilerStubTest
        OctarineMemoryAndAllocTest
        OctarineShippedPakSmokeTest
)
if (TARGET OctarineTraceAndTimingNoProfilingTest)
    list(APPEND _octarine_all_test_targets OctarineTraceAndTimingNoProfilingTest)
endif ()

if (TARGET octarine_game_module AND EXISTS "${OCTARINE_GAME_MODULE_DIR}/tests/CMakeLists.txt")
    add_subdirectory("${OCTARINE_GAME_MODULE_DIR}/tests" GameModuleTests)
    get_directory_property(_game_module_test_targets DIRECTORY "${OCTARINE_GAME_MODULE_DIR}/tests" BUILDSYSTEM_TARGETS)
    if (_game_module_test_targets)
        add_custom_target(octarine_game_module_tests DEPENDS ${_game_module_test_targets})
        list(APPEND _octarine_all_test_targets octarine_game_module_tests)
    endif ()
endif ()

add_custom_target(octarine_all_tests DEPENDS ${_octarine_all_test_targets})

message(STATUS "Octarine: Tests ENABLED")
