#version 450

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 2, binding = 0) uniform sampler2D u_sprite_tex;

layout(std140, set = 3, binding = 0) uniform PixelOutlineBlock {
    vec4 u_outline_color; // rgb = outline color, a = outline alpha/intensity
    vec4 u_texel_params;  // xy = texel step (1/w, 1/h), z = eightWay (>0.5), w = innerGlow [0..1]
};

void main() {
    vec4 center = texture(u_sprite_tex, v_uv);
    vec2 step_uv = u_texel_params.xy;

    float n_alpha = max(
        max(texture(u_sprite_tex, v_uv + vec2( step_uv.x, 0.0)).a,
            texture(u_sprite_tex, v_uv + vec2(-step_uv.x, 0.0)).a),
        max(texture(u_sprite_tex, v_uv + vec2(0.0,  step_uv.y)).a,
            texture(u_sprite_tex, v_uv + vec2(0.0, -step_uv.y)).a)
    );

    if (u_texel_params.z > 0.5) {
        float diag_alpha = max(
            max(texture(u_sprite_tex, v_uv + vec2( step_uv.x,  step_uv.y)).a,
                texture(u_sprite_tex, v_uv + vec2(-step_uv.x,  step_uv.y)).a),
            max(texture(u_sprite_tex, v_uv + vec2( step_uv.x, -step_uv.y)).a,
                texture(u_sprite_tex, v_uv + vec2(-step_uv.x, -step_uv.y)).a)
        );
        n_alpha = max(n_alpha, diag_alpha);
    }

    vec4 base = center * v_color;
    float outline_mask = (1.0 - step(0.05, center.a)) * step(0.05, n_alpha);
    vec3 rgb = mix(base.rgb, u_outline_color.rgb, clamp(outline_mask + center.a * u_texel_params.w, 0.0, 1.0));
    float a = max(base.a, outline_mask * u_outline_color.a * v_color.a);
    o_color = vec4(rgb, a);
}
