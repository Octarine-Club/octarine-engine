// Octarine Engine - Optional SDL3 SDL_GPURenderState helper header for Vulkan GLSL 450.
#ifndef OCTARINE_SDL3_GLSL
#define OCTARINE_SDL3_GLSL

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 2, binding = 0) uniform sampler2D u_sprite_tex;

#define OCTARINE_EXTRA_SAMPLER(extra_slot, var_name) \
    layout(set = 2, binding = (1 + (extra_slot))) uniform sampler2D var_name

#define OCTARINE_UNIFORMS(block_name) \
    layout(std140, set = 3, binding = 0) uniform block_name

vec4 oct_sample_sprite(vec2 uv) { return texture(u_sprite_tex, uv); }
float oct_luminance(vec3 rgb) { return dot(rgb, vec3(0.2126, 0.7152, 0.0722)); }
vec3 oct_apply_hit_flash(vec3 base_rgb, vec3 flash_rgb, float amount) {
    return mix(base_rgb, flash_rgb, clamp(amount, 0.0, 1.0));
}

#endif
