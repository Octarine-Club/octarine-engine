import octarine.render2d;

[[vk::binding(1, 2)]]
Sampler2D u_palette_lut;

[[vk::binding(0, 3)]]
cbuffer PaletteFlashBlock {
    float4 u_flash_color_amt; // rgb = flash color, a = flash mix [0..1]
    float4 u_lut_params;      // x = lutRowV, y = lutBlend [0..1], z = alphaCutoff, w = pad0
};

[shader("fragment")]
float4 main(FragmentInput input) : SV_Target0 {
    float4 texel = sampleSprite(input.uv);
    if (texel.a <= u_lut_params.z) {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float3 lutRgb = samplePaletteLut(u_palette_lut, texel.r, u_lut_params.x);
    float3 baseRgb = lerp(texel.rgb, lutRgb, u_lut_params.y) * input.color.rgb;
    float3 finalRgb = applyHitFlash(baseRgb, u_flash_color_amt.rgb, u_flash_color_amt.a);
    return float4(finalRgb, texel.a * input.color.a);
}
