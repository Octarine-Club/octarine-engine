# SPDX-FileCopyrightText: 2026 Octarine Club
# SPDX-License-Identifier: MIT
octarine_add_fuzz_target(fuzz_shaderc
        fuzz_shaderc.cpp
        LIBS octarine_shaderc_core
)
