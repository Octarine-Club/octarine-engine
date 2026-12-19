import octarine.render2d;

[[vk::binding(0, 3)]]
cbuffer PixelOutlineBlock {
    float4 u_outline_color; // rgb = outline color, a = outline alpha/intensity
    float4 u_texel_params;  // xy = texel step (1/w, 1/h), z = eightWay (>0.5), w = innerGlow [0..1]
};

[shader("fragment")]
float4 main(FragmentInput input) : SV_Target0 {
    float4 center = sampleSprite(input.uv);
    float outlineMask = computePixelOutlineMask(input.uv, center.a, u_texel_params.xy, u_texel_params.z > 0.5, 0.05);
    float4 base = center * input.color;
    float3 rgb = lerp(base.rgb, u_outline_color.rgb, saturate(outlineMask + center.a * u_texel_params.w));
    float a = max(base.a, outlineMask * u_outline_color.a * input.color.a);
    return float4(rgb, a);
}
