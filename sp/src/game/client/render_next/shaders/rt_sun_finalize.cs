// r_dynamic_shadows 2: the fraction of each pixel's shadow rays that reached the sun. Rays still
// pending after the last round crossed too many alpha-tested layers and count as shadowed.

cbuffer g_RootConstants : register(b1)
{
    uint2 g_size;
    uint g_ray_count;
};

RWStructuredBuffer<uint> g_lit_count : register(u0);
RWTexture2D<float> g_visibility : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    if (any(pixel >= g_size))
        return;
    g_visibility[pixel] = g_lit_count[pixel.y * g_size.x + pixel.x] / (float)max(g_ray_count, 1u);
}
