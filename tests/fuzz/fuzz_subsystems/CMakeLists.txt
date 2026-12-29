octarine_add_fuzz_target(fuzz_shader_reflection
        fuzz_shader_reflection.cpp
        LIBS octarine_renderer
)

octarine_add_fuzz_target(fuzz_asset_pak
        fuzz_asset_pak.cpp
        LIBS octarine_assets ZLIB::ZLIB
)

octarine_add_fuzz_target(fuzz_dev_input
        fuzz_dev_input.cpp
        LIBS octarine_engine
)
