octarine_add_fuzz_target(fuzz_ldtk_parsers
        fuzz_ldtk_parsers.cpp
        LIBS octarine_systems nlohmann_json::nlohmann_json
)
