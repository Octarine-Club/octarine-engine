// Octarine Engine - Optional SDL3 SDL_GPURenderState helper header for HLSL (SM 6.0 / shadercross / dxc).
#ifndef OCTARINE_SDL3_HLSL
#define OCTARINE_SDL3_HLSL

struct FragmentInput {
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
};

Texture2D<float4> u_sprite_tex : register(t0, space2);
SamplerState u_sprite_sampler : register(s0, space2);

float4 oct_sample_sprite(float2 uv) { return u_sprite_tex.Sample(u_sprite_sampler, uv); }
float oct_luminance(float3 rgb) { return dot(rgb, float3(0.2126, 0.7152, 0.0722)); }
float3 oct_apply_hit_flash(float3 baseRgb, float3 flashRgb, float amount) {
    return lerp(baseRgb, flashRgb, saturate(amount));
}

#endif
