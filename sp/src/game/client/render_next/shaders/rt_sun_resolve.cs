#include "surface_material.hlsli"
#include "rt_sun_common.hlsli"

// r_dynamic_shadows 2: classifies the closest RadeonRays hits of the static and the dynamic geometry.
// A ray that misses or reaches a sky face first sees the sun. One that reaches an alpha-tested caster
// where its texture is transparent continues behind it in the next round; any other hit is a shadow.

static const uint RENDER_NEW_MAX_TEXTURES = 2048;

cbuffer g_RootConstants : register(b1)
{
    uint2 g_size;
    uint g_alpha_test;
    uint g_has_static;
    uint g_has_dynamic;
};

RWStructuredBuffer<RrRay> g_rays : register(u0);
RWStructuredBuffer<uint> g_ray_state : register(u1);
RWStructuredBuffer<uint> g_lit_count : register(u2);
RWStructuredBuffer<RrHit> g_static_hits : register(u3);
RWStructuredBuffer<RrHit> g_dynamic_hits : register(u4);
RWStructuredBuffer<RtTriangle> g_static_triangles : register(u5);
RWStructuredBuffer<RtTriangle> g_dynamic_triangles : register(u6);

// bsp_loader.h Vertex
struct SceneVertex
{
    float3 position;
    float3 normal;
    float2 uv;
    float2 lightmap_uv;
    float4 bone_weights;
    uint4 bone_indices;
    float blend_weight;
    float4 tangent;
};

StructuredBuffer<SceneVertex> g_vertices : register(t7);
StructuredBuffer<uint> g_indices : register(t8);
StructuredBuffer<MaterialData> g_materials : register(t9);
Texture2D g_textures[RENDER_NEW_MAX_TEXTURES] : register(t0, space1);
SamplerState g_sampler : register(s0, space2);

// ShadeSurface's opacity for the alpha test, without detail textures and blend masks.
bool PassesAlphaTest(RtTriangle tri, float2 barycentrics)
{
    MaterialData material = g_materials[tri.material_index];
    if (material.albedo_texture_id == 0)
        return true;
    if ((material.flags & (MATERIAL_ENVMAP_BASE_ALPHA | MATERIAL_SELFILLUM | MATERIAL_OPAQUE_ALPHA)) != 0)
        return true;

    SceneVertex v0 = g_vertices[tri.vertex_offset + g_indices[tri.first_index]];
    SceneVertex v1 = g_vertices[tri.vertex_offset + g_indices[tri.first_index + 1]];
    SceneVertex v2 = g_vertices[tri.vertex_offset + g_indices[tri.first_index + 2]];
    float3 weights = float3(1 - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    float2 uv = v0.uv * weights.x + v1.uv * weights.y + v2.uv * weights.z;

    // Mip 0, like vrad_rt: thin holes in distant fences still let the sun through.
    float alpha = g_textures[NonUniformResourceIndex(material.albedo_texture_id)].SampleLevel(
        g_sampler, TransformMaterialUV(uv, material.base_transform), 0).a;
    if (material.albedo2_texture_id != 0)
    {
        float blend = saturate(v0.blend_weight * weights.x + v1.blend_weight * weights.y + v2.blend_weight * weights.z);
        float second = g_textures[NonUniformResourceIndex(material.albedo2_texture_id)].SampleLevel(
            g_sampler, TransformMaterialUV(uv, material.base2_transform), 0).a;
        alpha = lerp(alpha, second, blend);
    }
    alpha *= material.opacity;
    float reference = material.alpha_test_reference > 0.0f ? material.alpha_test_reference : 0.5f;
    return alpha >= reference;
}

// RadeonRays reports barycentrics but no distance: recover it from the triangle.
float HitDistance(RrRay ray, RtTriangle tri, float2 uv)
{
    float3 p = tri.v0 + (tri.v1 - tri.v0) * uv.x + (tri.v2 - tri.v0) * uv.y;
    return dot(p - ray.origin, ray.direction);
}

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    if (any(pixel >= g_size))
        return;
    uint index = pixel.y * g_size.x + pixel.x;
    if (g_ray_state[index] != kRayPending)
        return;

    RrRay ray = g_rays[index];
    bool hit = false;
    float best_t = 0;
    RtTriangle best;
    float2 best_uv = 0;
    if (g_has_static != 0)
    {
        RrHit h = g_static_hits[index];
        if (h.inst_id != kRrMiss)
        {
            best = g_static_triangles[h.prim_id];
            best_uv = h.uv;
            best_t = HitDistance(ray, best, h.uv);
            hit = true;
        }
    }
    if (g_has_dynamic != 0)
    {
        RrHit h = g_dynamic_hits[index];
        if (h.inst_id != kRrMiss)
        {
            RtTriangle tri = g_dynamic_triangles[h.prim_id];
            float t = HitDistance(ray, tri, h.uv);
            if (!hit || t < best_t)
            {
                best = tri;
                best_uv = h.uv;
                best_t = t;
                hit = true;
            }
        }
    }

    bool lit = !hit || best.material_index == kSkyMaterial;
    bool shadowed = !lit && (best.material_index == kNoMaterial || g_alpha_test == 0 || PassesAlphaTest(best, best_uv));
    if (lit || shadowed)
    {
        if (lit)
            g_lit_count[index] += 1;
        g_ray_state[index] = kRayDone;
        ray.min_t = 1;
        ray.max_t = -1;
    }
    else
    {
        // Through a transparent texel: continue just behind it.
        ray.min_t = best_t + 0.05f + best_t * 1e-5f;
    }
    g_rays[index] = ray;
}
