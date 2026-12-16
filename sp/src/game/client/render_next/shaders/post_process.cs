#include "color_space.hlsli"

// r_rendernext_hdr: bloom, tone mapping and dithering of the resolved, pre-exposed HDR color into
// the shared 8-bit sRGB target.

Texture2D<float4> g_hdr_color : register(t0);
RWTexture2D<float4> g_output_color : register(u1);
Texture2D<float4> g_bloom : register(t2);
SamplerState g_linear_clamp : register(s3);

cbuffer g_RootConstants : register(b1)
{
    uint g_tonemapper;       // 0: Source (clip), 1: AgX, 2: Khronos PBR Neutral, 3: ACES (Hill fit), 4: Uncharted 2
    float g_bloom_intensity; // lerp weight of the bloom, 0 = off
    float g_bloom_scale;     // 1 / bloom mip count: the chain holds the sum of its blurs
    uint g_frame_index;
    uint g_agx_look;         // 0: base, 1: punchy
    uint g_dither;
    float g_filmic_white;         // Uncharted 2: linear white point
    float g_filmic_exposure_bias; // Uncharted 2: exposure applied before the curve
    float g_output_scale;         // linear scale after tone mapping (the water reflection: 1/4)
};

// AgX (Troy Sobotka), minimal fit by Benjamin Wrensch (iolite-engine.com, 2023): sRGB primaries,
// log2 encoding over [-12.47, 4.03] EV around middle grey and a polynomial sigmoid.
float3 AgxContrastApprox(float3 x)
{
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    return 15.5f * x4 * x2 - 40.14f * x4 * x + 31.96f * x4 - 6.868f * x2 * x + 0.4298f * x2 + 0.1191f * x - 0.00232f;
}

float3 Agx(float3 color)
{
    // The GLSL matrices are column-major; row-vector multiplication uses them as written.
    static const float3x3 kInset = float3x3(
        0.842479062253094f, 0.0423282422610123f, 0.0423756549057051f,
        0.0784335999999992f, 0.878468636469772f, 0.0784336f,
        0.0792237451477643f, 0.0791661274605434f, 0.879142973793104f);
    static const float3x3 kOutset = float3x3(
        1.19687900512017f, -0.0528968517574562f, -0.0529716355144438f,
        -0.0980208811401368f, 1.15190312990417f, -0.0980434501171241f,
        -0.0990297440797205f, -0.0989611768448433f, 1.15107367264116f);
    static const float kMinEv = -12.47393f;
    static const float kMaxEv = 4.026069f;

    color = mul(max(color, 0.0f), kInset);
    color = clamp(log2(max(color, 1e-10f)), kMinEv, kMaxEv);
    color = AgxContrastApprox((color - kMinEv) / (kMaxEv - kMinEv));
    if (g_agx_look == 1)
    {
        // Punchy look: power 1.35, saturation 1.4.
        float luma = dot(color, float3(0.2126f, 0.7152f, 0.0722f));
        color = pow(max(color, 0.0f), 1.35f);
        color = luma + 1.4f * (color - luma);
    }
    color = mul(color, kOutset);
    // The sigmoid output is display encoded for a 2.2 power EOTF.
    return pow(saturate(color), 2.2f);
}

// Khronos PBR Neutral (2024): identity up to 0.76, then compresses the peak towards white with a
// little desaturation, preserving hue and base colors.
float3 PbrNeutral(float3 color)
{
    static const float kStartCompression = 0.8f - 0.04f;
    static const float kDesaturation = 0.15f;
    color = max(color, 0.0f);
    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08f ? x - 6.25f * x * x : 0.04f;
    color -= offset;
    float peak = max(color.r, max(color.g, color.b));
    if (peak < kStartCompression)
        return color;
    static const float d = 1.0f - kStartCompression;
    float new_peak = 1.0f - d * d / (peak + d - kStartCompression);
    color *= new_peak / peak;
    float g = 1.0f - 1.0f / (kDesaturation * (peak - new_peak) + 1.0f);
    return lerp(color, new_peak, g);
}

// ACES RRT + ODT fit by Stephen Hill (BakingLab), for reference.
float3 AcesHill(float3 color)
{
    static const float3x3 kInput = float3x3(
        0.59719f, 0.35458f, 0.04823f,
        0.07600f, 0.90834f, 0.01566f,
        0.02840f, 0.13383f, 0.83777f);
    static const float3x3 kOutput = float3x3(
        1.60475f, -0.53108f, -0.07367f,
        -0.10208f, 1.10813f, -0.00605f,
        -0.00327f, -0.07276f, 1.07602f);
    color = mul(kInput, max(color, 0.0f));
    float3 a = color * (color + 0.0245786f) - 0.000090537f;
    float3 b = color * (0.983729f * color + 0.4329510f) + 0.238081f;
    return saturate(mul(kOutput, a / b));
}

// Uncharted 2 filmic curve (John Hable, "Uncharted 2: HDR Lighting", GDC 2010): shoulder strength,
// linear strength, linear angle, toe strength, toe numerator and denominator.
float3 HableCurve(float3 x)
{
    static const float A = 0.15f, B = 0.50f, C = 0.10f, D = 0.20f, E = 0.02f, F = 0.30f;
    return (x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F) - E / F;
}

float3 Uncharted2(float3 color)
{
    float3 curve = HableCurve(max(color, 0.0f) * g_filmic_exposure_bias);
    return saturate(curve / HableCurve(g_filmic_white).x);
}

float3 ToneMap(float3 color)
{
    if (g_tonemapper == 4)
        return Uncharted2(color);
    if (g_tonemapper == 1)
        return Agx(color);
    if (g_tonemapper == 2)
        return PbrNeutral(color);
    if (g_tonemapper == 3)
        return AcesHill(color);
    return color; // Source: clip, like the 8-bit framebuffer
}

float Hash(uint2 pixel, uint frame)
{
    uint h = pixel.x * 73856093u ^ pixel.y * 19349663u ^ frame * 83492791u;
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return float(h) * (1.0f / 4294967296.0f);
}

[numthreads(16, 16, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint2 texture_size;
    g_output_color.GetDimensions(texture_size.x, texture_size.y);
    if (any(dispatch_thread_id.xy >= texture_size))
        return;

    uint2 pixel = dispatch_thread_id.xy;
    float4 color = g_hdr_color.Load(int3(pixel, 0));
    if (g_bloom_intensity > 0.0f)
    {
        float2 uv = (float2(pixel) + 0.5f) / float2(texture_size);
        float3 bloom = g_bloom.SampleLevel(g_linear_clamp, uv, 0.0f).rgb * g_bloom_scale;
        // Energy conserving: the bloom redistributes light instead of adding it. Premultiplied
        // pixels over the native sky bloom by their coverage.
        color.rgb = lerp(color.rgb, bloom * color.a, g_bloom_intensity);
    }

    float3 encoded = LinearToSrgb(ToneMap(color.rgb) * g_output_scale);
    if (g_dither != 0)
    {
        // Triangular noise of +-1 LSB hides the 8-bit banding of smooth gradients.
        float noise = Hash(pixel, g_frame_index) + Hash(pixel + 7919u, g_frame_index) - 1.0f;
        encoded = saturate(encoded + noise / 255.0f);
    }
    g_output_color[pixel] = float4(encoded, saturate(color.a));
}
