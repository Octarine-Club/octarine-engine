# =============================================================================
# Octarine Engine Headless libFuzzer Harnesses (Opt-In: OCTARINE_BUILD_FUZZERS)
# =============================================================================

function(octarine_add_fuzz_target NAME)
    cmake_parse_arguments(ARG "" "" "LIBS;INCLUDES;DEFINES" ${ARGN})
    set(_sources ${ARG_UNPARSED_ARGUMENTS})
    if (NOT _sources)
        message(FATAL_ERROR "octarine_add_fuzz_target(${NAME}): at least one source file is required")
    endif ()

    add_executable(${NAME} ${_sources})
    set_target_properties(${NAME} PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/fuzz"
            RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin/fuzz"
            RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin/fuzz"
            RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin/fuzz"
    )
    target_include_directories(${NAME} PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/libs"
            ${ARG_INCLUDES}
    )
    if (ARG_DEFINES)
        target_compile_definitions(${NAME} PRIVATE ${ARG_DEFINES})
    endif ()
    if (ARG_LIBS)
        target_link_libraries(${NAME} PRIVATE ${ARG_LIBS})
    else ()
        target_link_libraries(${NAME} PRIVATE octarine_core)
    endif ()

    target_compile_options(${NAME} PRIVATE
            -Wall -Wextra -Wpedantic
            -ffp-contract=off
    )
    target_link_options(${NAME} PRIVATE -fsanitize=fuzzer)

    set_property(GLOBAL APPEND PROPERTY OCTARINE_FUZZ_TARGETS ${NAME})
endfunction()

# Smoke target verifying the libFuzzer + ASan + UBSan toolchain end-to-end.
add_subdirectory(smoke)

# Per-subsystem fuzz harness subdirectories.
add_subdirectory(fuzz_ecs)
add_subdirectory(fuzz_ldtk_parsers)
add_subdirectory(fuzz_lua_bindings)
add_subdirectory(fuzz_core_math)
add_subdirectory(fuzz_particle_render)
add_subdirectory(fuzz_shaderc)
add_subdirectory(fuzz_subsystems)

get_property(_octarine_all_fuzz_targets GLOBAL PROPERTY OCTARINE_FUZZ_TARGETS)
if (_octarine_all_fuzz_targets)
    add_custom_target(octarine_all_fuzzers DEPENDS ${_octarine_all_fuzz_targets})
endif ()

message(STATUS "Octarine: Fuzz targets ENABLED (${_octarine_all_fuzz_targets})")
