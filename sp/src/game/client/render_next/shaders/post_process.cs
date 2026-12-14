#include "color_space.hlsli"

Texture2D<float4> g_hdr_color : register(t0);
RWTexture2D<float4> g_output_color : register(u1);

// Stage 1 of the HDR pipeline: clip like Source's 8-bit framebuffer, so the image matches
// r_rendernext_hdr 0. The color is premultiplied (the native sky can show through where
// alpha < 1); the composite reads it through an sRGB decode, so only rgb is encoded.
[numthreads(16, 16, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint2 texture_size;
    g_output_color.GetDimensions(texture_size.x, texture_size.y);
    if (any(dispatch_thread_id.xy >= texture_size))
        return;

    float4 color = g_hdr_color.Load(int3(dispatch_thread_id.xy, 0));
    g_output_color[dispatch_thread_id.xy] = float4(LinearToSrgb(color.rgb), saturate(color.a));
}
