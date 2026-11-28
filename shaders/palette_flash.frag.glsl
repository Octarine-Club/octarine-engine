#version 450

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 2, binding = 0) uniform sampler2D u_sprite_tex;
layout(set = 2, binding = 1) uniform sampler2D u_palette_lut;

layout(std140, set = 3, binding = 0) uniform PaletteFlashBlock {
    vec4 u_flash_color_amt; // rgb = flash color, a = flash mix [0..1]
    vec4 u_lut_params;      // x = lutRowV, y = lutBlend [0..1], z = alphaCutoff, w = pad0
};

void main() {
    vec4 texel = texture(u_sprite_tex, v_uv);
    if (texel.a <= u_lut_params.z) {
        o_color = vec4(0.0);
        return;
    }
    vec3 lut_rgb = texture(u_palette_lut, vec2(texel.r, u_lut_params.x)).rgb;
    vec3 base_rgb = mix(texel.rgb, lut_rgb, u_lut_params.y) * v_color.rgb;
    vec3 final_rgb = mix(base_rgb, u_flash_color_amt.rgb, u_flash_color_amt.a);
    o_color = vec4(final_rgb, texel.a * v_color.a);
}
