set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)

get_filename_component(_octarine_cmake_dir "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(VCPKG_CMAKE_CONFIGURE_OPTIONS
    "-DCMAKE_USER_MAKE_RULES_OVERRIDE=${_octarine_cmake_dir}/gcc15-slp-workaround.cmake"
)
unset(_octarine_cmake_dir)

# Build SDL3's Linux ALSA and PipeWire audio backends against host dev headers
# and load libasound.so.2 / libpipewire-0.3.so.0 via dlopen at runtime rather
# than pulling vcpkg's static alsa port. Disable libdecor (absent on Debian 11 /
# Steam Runtime 3.0 Sniper) while keeping Wayland and X11 support enabled.
if(PORT STREQUAL "sdl3")
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS
        "-DSDL_ALSA=ON"
        "-DSDL_ALSA_SHARED=ON"
        "-DSDL_PIPEWIRE=ON"
        "-DSDL_PIPEWIRE_SHARED=ON"
        "-DSDL_WAYLAND_LIBDECOR=OFF"
    )
endif()
