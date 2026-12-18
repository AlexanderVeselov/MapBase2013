// Packs a light's depth cube, rendered by RenderShadowmapsTask with six faces side by side, into
// the words of LightmapAtlas::static_depths: per face edge x edge texels, two FP16 axial depths
// per word, as vrad_rt's bake.hlsl writes them. Nothing rendered, not even a sky face, is a miss at
// FP16's 65504.

Texture2D<float> g_depth : register(t0);
RWStructuredBuffer<uint> g_words : register(u1);

cbuffer g_RootConstants : register(b1)
{
    uint g_edge;
    float g_a;      // far / (far - near) of the face projection
    float g_near_a; // near * g_a
    uint g_words_count;
};

float AxialDepth(uint k)
{
    uint face = k / (g_edge * g_edge);
    uint x = k % g_edge, y = (k / g_edge) % g_edge;
    float z = g_depth.Load(int3(face * g_edge + x, y, 0));
    // z = a - near * a / w
    return z >= 1 ? 65504 : min(g_near_a / (g_a - z), 65504);
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_words_count)
        return;
    g_words[id.x] = f32tof16(AxialDepth(id.x * 2)) | (f32tof16(AxialDepth(id.x * 2 + 1)) << 16);
}
