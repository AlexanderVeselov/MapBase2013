#include "color_space.hlsli"

// Luminance histogram of the resolved HDR color for AutoExposureTask.
//
// Mode 1 (Source): as CLuminanceHistogramSystem measures it, the luminance of the gamma-encoded,
// exposed framebuffer color inside the exposure center region, in linear bins over [0, 4]. HDR
// values keep counting above 1.0, which the 8-bit framebuffer clips.
//
// Mode 2 (modern): scene luminance (exposure removed) in log2 bins, each pixel weighted by a
// center-weighted metering mask. Counts are fixed point, kWeightScale per full-weight pixel.

static const uint kBinCount = 256;
static const float kSourceMaxLuminance = 4.0f;
static const float kWeightScale = 16.0f;

Texture2D<float4> g_hdr_color : register(t0);
RWStructuredBuffer<uint> g_histogram : register(u1);

cbuffer g_RootConstants : register(b1)
{
    uint2 g_region_min;
    uint2 g_region_max; // exclusive
    uint g_mode;
    float g_inv_exposure;   // mode 2: undoes the pre-exposure of the scene color
    float g_log2_min;       // mode 2: log2 luminance of the first bin
    float g_bins_per_stop;  // mode 2
    float g_center_weight;  // mode 2: 0 = average metering, 1 = edges do not count
};

groupshared uint gs_histogram[kBinCount];

float3 LinearToSrgbUnclamped(float3 color)
{
    color = max(color, 0.0f);
    float3 srgb_low = color * 12.92f;
    float3 srgb_high = 1.055f * pow(color, 1.0f / 2.4f) - 0.055f;
    return lerp(srgb_high, srgb_low, step(color, 0.0031308f));
}

[numthreads(16, 16, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID, uint group_index : SV_GroupIndex)
{
    gs_histogram[group_index] = 0;
    GroupMemoryBarrierWithGroupSync();

    uint2 pixel = g_region_min + dispatch_thread_id.xy;
    if (all(pixel < g_region_max))
    {
        float3 color = g_hdr_color.Load(int3(pixel, 0)).rgb;
        if (g_mode == 1)
        {
            // Source's Luminance() weights (common_ps_fxc.h).
            float luminance = dot(LinearToSrgbUnclamped(color), float3(0.30f, 0.59f, 0.11f));
            uint bin = min(uint(luminance * (kBinCount / kSourceMaxLuminance)), kBinCount - 1);
            InterlockedAdd(gs_histogram[bin], 1);
        }
        else
        {
            float luminance = dot(max(color, 0.0f), float3(0.2126f, 0.7152f, 0.0722f)) * g_inv_exposure;
            float position = (log2(max(luminance, 1e-10f)) - g_log2_min) * g_bins_per_stop;
            uint bin = uint(clamp(position, 0.0f, float(kBinCount - 1)));
            float2 size = float2(g_region_max - g_region_min);
            float2 offset = (float2(pixel - g_region_min) + 0.5f) / size * 2.0f - 1.0f;
            float weight = 1.0f - g_center_weight * saturate(dot(offset, offset) * 0.5f);
            uint count = uint(weight * kWeightScale + 0.5f);
            if (count != 0)
                InterlockedAdd(gs_histogram[bin], count);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint count = gs_histogram[group_index];
    if (count != 0)
        InterlockedAdd(g_histogram[group_index], count);
}
