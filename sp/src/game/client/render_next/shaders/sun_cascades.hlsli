struct SunCascade
{
    float4x4 world_to_shadow;
    float split_depth;
    float fade_start;
    float texel_size;
    float inv_resolution;
    uint atlas_tile;     // local shadows: tile corner, x | y << 8 in 128-texel cells; ~0 without casters
    float3 padding;
};
StructuredBuffer<SunCascade> g_cascades : register(t9);
