// Octarine Engine - Ergonomic 2D fragment shader module for SDL3 SDL_GPURenderState.
// Pure Slang (zero custom DSL or macros) for full slangd LSP support.
module render2d;

public struct FragmentInput {
    public float4 color : COLOR0;
    public float2 uv : TEXCOORD0;
};

// SDL3 2D GPU renderer always binds the primary sprite/target texture to set 2, binding 0.
[[vk::binding(0, 2)]]
public Sampler2D u_sprite_tex;

public float4 sampleSprite(float2 uv) {
    return u_sprite_tex.Sample(uv);
}

public float luminance(float3 rgb) {
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}

public float3 applyHitFlash(float3 baseRgb, float3 flashRgb, float amount) {
    return lerp(baseRgb, flashRgb, saturate(amount));
}

public float3 samplePaletteLut(Sampler2D lutTex, float indexU, float rowV) {
    return lutTex.Sample(float2(indexU, rowV)).rgb;
}

public float computePixelOutlineMask(float2 uv, float centerAlpha, float2 stepUv, bool eightWay,
                                     float alphaThreshold = 0.05) {
    float nAlpha = max(
        max(sampleSprite(uv + float2(stepUv.x, 0.0)).a, sampleSprite(uv + float2(-stepUv.x, 0.0)).a),
        max(sampleSprite(uv + float2(0.0, stepUv.y)).a, sampleSprite(uv + float2(0.0, -stepUv.y)).a)
    );
    if (eightWay) {
        float dAlpha = max(
            max(sampleSprite(uv + float2(stepUv.x, stepUv.y)).a, sampleSprite(uv + float2(-stepUv.x, stepUv.y)).a),
            max(sampleSprite(uv + float2(stepUv.x, -stepUv.y)).a, sampleSprite(uv + float2(-stepUv.x, -stepUv.y)).a)
        );
        nAlpha = max(nAlpha, dAlpha);
    }
    return (1.0 - step(alphaThreshold, centerAlpha)) * step(alphaThreshold, nAlpha);
}

public float computePixelOutlineMask(float2 uv, float2 stepUv, bool eightWay, float alphaThreshold = 0.05) {
    return computePixelOutlineMask(uv, sampleSprite(uv).a, stepUv, eightWay, alphaThreshold);
}
