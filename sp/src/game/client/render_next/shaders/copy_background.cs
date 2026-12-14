#include "color_space.hlsli"

// r_rendernext_hdr: Source's render target with the native 3D skybox (8-bit sRGB, already exposed
// with the frame's tone mapping scale), as opaque linear scene color.
Texture2D<float4> g_background : register(t0);
RWTexture2D<float4> g_output_color : register(u1);

[numthreads(16, 16, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint2 texture_size;
    g_output_color.GetDimensions(texture_size.x, texture_size.y);
    if (any(dispatch_thread_id.xy >= texture_size))
        return;
    float3 color = g_background.Load(int3(dispatch_thread_id.xy, 0)).rgb;
    g_output_color[dispatch_thread_id.xy] = float4(SrgbToLinear(color), 1.0f);
}
