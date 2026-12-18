#include "sun_cascades.hlsli"

// The sky faces of a light's depth cube (RenderShadowmapsTask): vrad_rt's rays stop at them, and
// the world batches do not hold them. Three vertices per triangle, no vertex buffer.

cbuffer g_RootConstants : register(b1)
{
    uint g_unused;
    uint g_cascade_index;  // the face's shadow matrix, as render_shadowmap.vs
};

StructuredBuffer<float3> g_sky_vertices : register(t0);

float4 main(uint vertex : SV_VertexID) : SV_POSITION
{
    return mul(float4(g_sky_vertices[vertex], 1.0f), g_cascades[g_cascade_index].world_to_shadow);
}
