# =============================================================================
# Octarine Engine Test Suite
# =============================================================================

enable_testing()

function(octarine_apply_test_warnings TARGET)
    if (MSVC)
        target_compile_options(${TARGET} PRIVATE /W4 /permissive- /MP /EHsc /bigobj /wd4201 /wd5321)
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${TARGET} PRIVATE /WX)
        else ()
            target_compile_options(${TARGET} PRIVATE $<IF:$<CONFIG:Debug>,,/WX>)
        endif ()
    else ()
        target_compile_options(${TARGET} PRIVATE -Wall -Wextra)
        if (OCTARINE_WARNINGS_AS_ERRORS)
            target_compile_options(${TARGET} PRIVATE -Werror)
        else ()
            target_compile_options(${TARGET} PRIVATE $<IF:$<CONFIG:Debug>,,-Werror>)
        endif ()
    endif ()
endfunction()

# -----------------------------------------------------------------------------
# Test Registration Helpers
# -----------------------------------------------------------------------------

# Generic test helper
function(octarine_add_test TARGET CTEST_NAME)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;DEFINES;INCLUDES" ${ARGN})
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
    if (NOT MSVC)
        target_compile_options(${TARGET} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility=hidden>
                $<$<NOT:$<CONFIG:Debug>>:-fvisibility-inlines-hidden>
        )
    endif ()
    add_test(NAME ${CTEST_NAME} COMMAND ${TARGET})
    if (OCTARINE_ENABLE_COVERAGE)
        set_tests_properties(${CTEST_NAME} PROPERTIES
                ENVIRONMENT "LLVM_PROFILE_FILE=${CMAKE_BINARY_DIR}/profraw/%p-%m.profraw")
    endif ()
endfunction()

# Engine-spanning test helper (links octarine_engine)
function(octarine_add_engine_test TARGET CTEST_NAME SOURCE)
    octarine_add_test(${TARGET} ${CTEST_NAME}
            SOURCES ${SOURCE}
            LIBS octarine_engine
            ${ARGN}
    )
    target_include_directories(${TARGET} PRIVATE "${PROJECT_SOURCE_DIR}/tests")
endfunction()

# Core ECS test helper (links octarine_core directly)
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
# Core ECS & Systems Tests
# -----------------------------------------------------------------------------

octarine_add_core_test(OctarineEcsTest EcsRegistryTest EcsRegistryTest.cpp)
octarine_add_core_test(OctarineEcsHierarchyTest EcsHierarchyTest EcsHierarchyTest.cpp)
octarine_add_core_test(OctarineCommandBufferTest CommandBufferTest CommandBufferTest.cpp)
octarine_add_core_test(OctarineEcsPropertyFuzzTest EcsPropertyFuzzTest EcsPropertyFuzzTest.cpp)
octarine_add_engine_test(OctarineGameplaySystemsTest GameplaySystemsTest GameplaySystemsTest.cpp)
octarine_add_engine_test(OctarineAudioSystemsTest AudioSystemsTest AudioSystemsTest.cpp)
octarine_add_engine_test(OctarineInputSystemTest InputSystemTest InputSystemTest.cpp)
octarine_add_core_test(OctarineSystemLogicTest SystemLogicTest SystemLogicTest.cpp)
octarine_add_core_test(OctarineCollisionResponseTest CollisionResponseTest CollisionResponseTest.cpp)
octarine_add_core_test(OctarineKDTreeCollisionSystemTest KDTreeCollisionSystemTest KDTreeCollisionSystemTest.cpp)
octarine_add_engine_test(OctarineLayoutInvariantsTest LayoutInvariantsTest LayoutInvariantsTest.cpp)
octarine_add_engine_test(OctarineZeroAllocFrameTest ZeroAllocFrameTest ZeroAllocFrameTest.cpp)
octarine_add_engine_test(OctarineRenderQueueStatsTest RenderQueueStatsTest RenderQueueStatsTest.cpp)

if (TARGET octarine_game_module AND EXISTS "${OCTARINE_GAME_MODULE_DIR}/tests/CMakeLists.txt")
    add_subdirectory("${OCTARINE_GAME_MODULE_DIR}/tests" GameModuleTests)
    get_directory_property(_game_module_test_targets DIRECTORY "${OCTARINE_GAME_MODULE_DIR}/tests" BUILDSYSTEM_TARGETS)
    if (_game_module_test_targets)
        add_custom_target(octarine_game_module_tests DEPENDS ${_game_module_test_targets})
    endif ()
endif ()
octarine_add_test(OctarineStateInspectorTest StateInspectorTest
        SOURCES StateInspectorTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/libs"
        LIBS octarine_core
)
octarine_add_test(OctarineGoldenPathIntegrationTest GoldenPathIntegrationTest
        SOURCES GoldenPathIntegrationTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/libs"
        LIBS octarine_core
)
octarine_add_test(OctarineSimulationFuzzTest SimulationFuzzTest
        SOURCES SimulationFuzzTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/libs"
        LIBS octarine_core
)
octarine_add_test(OctarineScenarioRunnerTest ScenarioRunnerTest
        SOURCES ScenarioRunnerTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/libs"
        LIBS octarine_core
)

octarine_add_test(OctarineEventBusTest EventBusTest
        SOURCES EventBusTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src"
        LIBS octarine_core
)

octarine_add_test(OctarineCryptoTest CryptoTest
        SOURCES CryptoTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src"
        LIBS octarine_assets octarine_core ${LUA_LIBRARIES}
)

# -----------------------------------------------------------------------------
# Asset Pipeline & Storage Tests
# -----------------------------------------------------------------------------

octarine_add_engine_test(OctarineAssetPipelineTest AssetPipelineTest AssetPipelineTest.cpp
        DEFINES ASSET_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/assets"
)

octarine_add_engine_test(OctarineAssetStoreTest AssetStoreTest AssetStoreTest.cpp)

octarine_add_test(OctarineAssetRefcounterTest AssetRefcounterTest
        SOURCES AssetRefcounterTest.cpp
        INCLUDES "${PROJECT_SOURCE_DIR}/src"
)

# Dedicated shipped-semantics asset layer (OCTARINE_SHIPPED=ON, OCTARINE_ALLOW_LOOSE_ASSETS=OFF)
# so ShippedPakSmokeTest exercises the exact shipped OpenAssetIO / AssetCatalog / DecryptLuaBytes
# branches even when ctest runs under the player-debug or asan-ubsan presets.
# Compiles the required octarine_core sources with OCTARINE_SHIPPED directly instead of linking
# non-shipped octarine_core, avoiding ODR collisions (e.g., MSVC LNK2005 on Logger::Info).
set(_octarine_shipped_test_sources
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AssetCatalog.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AssetManager.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AssetPak.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/AudioClipStore.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/FontStore.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/GlyphAtlas.cpp"
        "${PROJECT_SOURCE_DIR}/src/AssetManager/TextureStore.cpp"
        "${PROJECT_SOURCE_DIR}/src/Game/GameConfig.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/IniParser.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/Logger.cpp"
        "${PROJECT_SOURCE_DIR}/src/General/LuaEscape.cpp"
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
target_link_libraries(octarine_assets_shipped_test PRIVATE spdlog::spdlog)

octarine_add_test(OctarineShippedPakSmokeTest ShippedPakSmokeTest
        SOURCES ShippedPakSmokeTest.cpp
        INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
        LIBS octarine_assets_shipped_test
)

octarine_add_engine_test(OctarineSceneSwapStressTest SceneSwapStressTest SceneSwapStressTest.cpp)

# -----------------------------------------------------------------------------
# Lua & Scripting Tests
# -----------------------------------------------------------------------------

octarine_add_engine_test(OctarineLuaApiTest LuaApiSmokeTest LuaApiSmokeTest.cpp
        DEFINES
            LUA_API_SMOKE_OUTPUT="${CMAKE_SOURCE_DIR}/generated/lua_api.smoke.lua"
            LUA_API_COMPONENTS_OUTPUT="${CMAKE_SOURCE_DIR}/generated/components.json"
            LUA_API_MODULES_OUTPUT="${CMAKE_SOURCE_DIR}/generated/modules.json"
)

octarine_add_engine_test(OctarineLuaBehaviorTest LuaBehaviorTest LuaBehaviorTest.cpp)
if (TARGET octarine_game_module)
    target_compile_definitions(OctarineLuaBehaviorTest PRIVATE OCTARINE_HAS_GAME_MODULE)
endif ()

octarine_add_engine_test(OctarineLuaModulesTest LuaModulesTest LuaModulesTest.cpp)
octarine_add_engine_test(OctarineLuaTableSerializerTest LuaTableSerializerTest LuaTableSerializerTest.cpp)
octarine_add_engine_test(OctarineParserRobustnessTest ParserRobustnessTest ParserRobustnessTest.cpp)
octarine_add_engine_test(OctarineHotReloadTest HotReloadTest HotReloadTest.cpp)

octarine_add_test(OctarineFileSandboxTest FileSandboxTest
        SOURCES FileSandboxTest.cpp
        LIBS octarine_lua
)

# -----------------------------------------------------------------------------
# Subsystems & Tooling Tests
# -----------------------------------------------------------------------------

octarine_add_test(OctarineProjectIniTest ProjectIniTest
        SOURCES ProjectIniTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src"
        LIBS octarine_core
)

octarine_add_core_test(OctarineSaveEnvelopeTest SaveEnvelopeTest SaveEnvelopeTest.cpp)
target_link_libraries(OctarineSaveEnvelopeTest PRIVATE ZLIB::ZLIB)
octarine_add_core_test(OctarineSaveStoreTest SaveStoreTest SaveStoreTest.cpp)

octarine_add_engine_test(OctarineUserSettingsTest UserSettingsTest UserSettingsTest.cpp)

octarine_add_test(OctarineFileWatcherTest FileWatcherTest
        SOURCES FileWatcherTest.cpp
        INCLUDES "${CMAKE_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}"
        LIBS octarine_core
)

octarine_add_engine_test(OctarineGameBakeTest GameBakeTest GameBakeTest.cpp
        DEFINES BAKE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/bake-project"
)

octarine_add_engine_test(OctarineRenderQueueTest RenderQueueTest RenderQueueTest.cpp)
octarine_add_engine_test(OctarineGpuRenderStateTest GpuRenderStateTest GpuRenderStateTest.cpp)
octarine_add_engine_test(OctarineShaderPipelineTest ShaderPipelineTest ShaderPipelineTest.cpp)
octarine_add_engine_test(OctarineTilemapSystemTest TilemapSystemTest TilemapSystemTest.cpp)
octarine_add_engine_test(OctarineUILayoutTest UILayoutTest UILayoutTest.cpp)
octarine_add_engine_test(OctarineDebugMenuRegistryTest DebugMenuRegistryTest DebugMenuRegistryTest.cpp)
octarine_add_engine_test(OctarineDebugThemeTest DebugThemeTest DebugThemeTest.cpp)
octarine_add_engine_test(OctarineEngineIconTest EngineIconTest EngineIconTest.cpp)

if (NOT OCTARINE_SHIPPED)
    octarine_add_test(OctarineDevListenServerTest DevListenServerTest
            SOURCES DevListenServerTest.cpp
            INCLUDES "${CMAKE_SOURCE_DIR}/src"
            LIBS octarine_engine
    )
endif ()

message(STATUS "Octarine: Tests ENABLED")
