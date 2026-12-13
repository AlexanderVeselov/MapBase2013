struct SunCascade
{
    float4x4 world_to_shadow;
    float split_depth;
    float fade_start;
    float texel_size;
    float inv_resolution;
};
StructuredBuffer<SunCascade> g_cascades : register(t9);
