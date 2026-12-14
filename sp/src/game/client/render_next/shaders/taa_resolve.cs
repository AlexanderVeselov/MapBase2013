#include "color_space.hlsli"

Texture2D<float4> g_current_color : register(t0);
Texture2D<float2> g_velocity : register(t1);
Texture2D<float> g_depth : register(t2);
Texture2D<float4> g_history_color : register(t3);
RWTexture2D<float4> g_output_color : register(u4);
SamplerState g_history_sampler : register(s5);

cbuffer g_RootConstants : register(b1)
{
    // Current clip space -> previous clip space (row-vector convention).
    float4x4 g_clip_reprojection;
    uint g_taa_enabled;
    uint g_has_history;
    uint g_hdr_output; // 1: linear HDR in and out (r_rendernext_hdr)
    uint g_history_filter; // 0: bilinear, 1: Catmull-Rom
};

static const float kHistoryWeight = 0.9f;

float4 SampleCurrentClamped(int2 pixel, uint2 texture_size)
{
    int2 clamped_pixel = clamp(pixel, int2(0, 0), int2(texture_size) - 1);
    return g_current_color.Load(int3(clamped_pixel, 0));
}

// The scene color is premultiplied (the native sky can show through where alpha < 1).
// Tone map by the color only, so alpha stays linear and the composite stays consistent.
float4 ReinhardToneMap(float4 color)
{
    return float4(color.rgb / (color.rgb + 1.0f), color.a);
}

float4 InverseReinhardToneMap(float4 color)
{
    return float4(color.rgb / max(1.0f - color.rgb, 1e-4f), color.a);
}

// Bilinear reprojection blurs the history a little every frame it moves by a fraction of a pixel,
// and with a 0.9 history weight the blur accumulates. A Catmull-Rom filter keeps the history sharp.
// Five bilinear taps: the 4x4 kernel's middle 2x2 in one tap, its edges in four, the corners
// (weights of the order of 1%) dropped and the rest renormalized.
float4 SampleHistory(float2 uv)
{
    if (g_history_filter == 0)
        return g_history_color.SampleLevel(g_history_sampler, uv, 0.0f);

    float2 size;
    g_history_color.GetDimensions(size.x, size.y);
    float2 position = uv * size;
    float2 center = floor(position - 0.5f) + 0.5f;
    float2 f = position - center;
    float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w3 = f * f * (-0.5f + 0.5f * f);
    float2 w12 = w1 + w2;
    float2 uv0 = (center - 1.0f) / size;
    float2 uv3 = (center + 2.0f) / size;
    float2 uv12 = (center + w2 / w12) / size;

    float4 result = g_history_color.SampleLevel(g_history_sampler, float2(uv12.x, uv0.y), 0.0f) * (w12.x * w0.y);
    result += g_history_color.SampleLevel(g_history_sampler, float2(uv0.x, uv12.y), 0.0f) * (w0.x * w12.y);
    result += g_history_color.SampleLevel(g_history_sampler, uv12, 0.0f) * (w12.x * w12.y);
    result += g_history_color.SampleLevel(g_history_sampler, float2(uv3.x, uv12.y), 0.0f) * (w3.x * w12.y);
    result += g_history_color.SampleLevel(g_history_sampler, float2(uv12.x, uv3.y), 0.0f) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    // The negative lobes can ring below zero next to bright edges; the neighbourhood clamp
    // handles the rest.
    return max(result / weight, 0.0f);
}

float2 ReprojectBackground(float2 uv)
{
    // Background has no motion vectors: reproject a point on the far plane by the camera motion.
    float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 1.0f, 1.0f);
    float4 prev_clip = mul(clip, g_clip_reprojection);
    if (prev_clip.w <= 1e-6f)
        return float2(0.0f, 0.0f);
    float2 prev_ndc = prev_clip.xy / prev_clip.w;
    float2 prev_uv = float2(prev_ndc.x, -prev_ndc.y) * 0.5f + 0.5f;
    return uv - prev_uv;
}

float2 SampleDilatedVelocity(int2 pixel, uint2 texture_size, float2 uv)
{
    float closest_depth = g_depth.Load(int3(pixel, 0));
    int2 closest_pixel = pixel;

    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            int2 sample_pixel = clamp(pixel + int2(x, y), int2(0, 0), int2(texture_size) - 1);
            float sample_depth = g_depth.Load(int3(sample_pixel, 0));
            if (sample_depth < closest_depth)
            {
                closest_depth = sample_depth;
                closest_pixel = sample_pixel;
            }
        }
    }

    if (closest_depth >= 1.0f)
        return ReprojectBackground(uv);
    return g_velocity.Load(int3(closest_pixel, 0));
}

[numthreads(16, 16, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint2 texture_size;
    g_output_color.GetDimensions(texture_size.x, texture_size.y);
    if (any(dispatch_thread_id.xy >= texture_size))
    {
        return;
    }

    int2 pixel = int2(dispatch_thread_id.xy);
    float4 current_sample = g_current_color.Load(int3(pixel, 0));
    if (g_taa_enabled == 0 || g_has_history == 0)
    {
        g_output_color[dispatch_thread_id.xy] = current_sample;
        return;
    }

    float2 uv = (float2(dispatch_thread_id.xy) + 0.5f) / float2(texture_size);
    float2 velocity = SampleDilatedVelocity(pixel, texture_size, uv);
    float2 history_uv = uv - velocity;
    bool history_valid = all(history_uv >= float2(0.0f, 0.0f)) && all(history_uv <= float2(1.0f, 1.0f));

    float4 neighborhood_min = current_sample;
    float4 neighborhood_max = current_sample;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            float4 neighbor = SampleCurrentClamped(pixel + int2(x, y), texture_size);
            neighborhood_min = min(neighborhood_min, neighbor);
            neighborhood_max = max(neighborhood_max, neighbor);
        }
    }

    float4 resolved = current_sample;
    if (history_valid)
    {
        // Additive light can have zero coverage. Reject stale coverage
        // before clamping history, leaving the current contribution intact.
        float4 history_sample = SampleHistory(history_uv);
        if (abs(history_sample.a - current_sample.a) > 0.125f)
            history_sample = current_sample;
        history_sample = clamp(history_sample, neighborhood_min, neighborhood_max);
        resolved = InverseReinhardToneMap(lerp(ReinhardToneMap(current_sample), ReinhardToneMap(history_sample),
            kHistoryWeight));
    }

    g_output_color[dispatch_thread_id.xy] = g_hdr_output != 0 ? resolved : float4(LinearToSrgb(resolved.rgb), resolved.a);
}
