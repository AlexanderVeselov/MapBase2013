Texture2D g_input_tex : register(t0);
RWTexture2D<float4> g_output_tex : register(u1);

float4 EncodeFloatRGBA(float v)
{
    if (v == 1.0f)
    {
        return float4(1.0f, 0.0f, 0.0f, 0.0f);
    }

    float4 enc = float4(1.0, 255.0, 65025.0, 16581375.0) * v;
    enc = frac(enc);
    enc -= enc.yzww * float4(1.0 / 255.0, 1.0 / 255.0, 1.0 / 255.0, 0.0);
    return enc;
}

cbuffer g_RootConstants : register(b1)
{
    // TAA jitter in pixels (+x right, +y down) that was applied when the depth was rasterized.
    float2 g_jitter_pixels;
};

float LoadDepth(int2 pixel, uint2 texture_size)
{
    return g_input_tex.Load(int3(clamp(pixel, int2(0, 0), int2(texture_size) - 1), 0)).r;
}

// Source keeps drawing (decals, particles, the view model) against this depth with its own
// unjittered camera. Post-projection depth is affine in screen space on a plane, so shift it
// back by the jitter along the one-sided gradient that stays on the same surface.
float UnjitterDepth(int2 pixel, uint2 texture_size, float depth)
{
    if (depth >= 1.0f || all(g_jitter_pixels == 0.0f))
        return depth;

    float2 gradient;
    [unroll]
    for (int axis = 0; axis < 2; ++axis)
    {
        int2 step = axis == 0 ? int2(1, 0) : int2(0, 1);
        float forward = LoadDepth(pixel + step, texture_size) - depth;
        float backward = depth - LoadDepth(pixel - step, texture_size);
        gradient[axis] = abs(forward) < abs(backward) ? forward : backward;
    }
    // A silhouette on both sides: keep the sample rather than extrapolating across an edge.
    if (any(abs(gradient) > 0.01f))
        return depth;
    return saturate(depth + dot(gradient, g_jitter_pixels));
}

[numthreads(16, 16, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint2 texture_size;
    g_output_tex.GetDimensions(texture_size.x, texture_size.y);
    if (any(dispatch_thread_id.xy >= texture_size))
    {
        return;
    }

    int2 pixel = int2(dispatch_thread_id.xy);
    float depth = UnjitterDepth(pixel, texture_size, g_input_tex.Load(int3(pixel, 0)).r);
    g_output_tex[dispatch_thread_id.xy] = EncodeFloatRGBA(depth);
}
