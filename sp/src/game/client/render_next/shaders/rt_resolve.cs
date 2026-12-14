#include "surface_material.hlsli"
#include "rt_common.hlsli"

// Classifies the closest RadeonRays hits of the static and the dynamic geometry after each round.
// A ray that reaches an alpha-tested caster where its texture is transparent continues behind it in
// the next round, as does one that reaches a surface which does not count this frame (the instance
// table's visibility): shadow rays count casters, reflection rays count what the opaque pass draws,
// whose lighting data is current. Otherwise:
//   shadow rays (g_mode 0): a miss or a sky face sees the sun; any other hit is a shadow.
//   reflection rays (g_mode 1): the hit is recorded for rt_reflect_shade.cs; misses and sky faces
//   record nothing and keep the cubemap.

static const uint RENDER_NEW_MAX_TEXTURES = 2048;
static const uint kModeShadow = 0;
static const uint kModeReflection = 1;

cbuffer g_RootConstants : register(b1)
{
    uint2 g_size;
    uint g_alpha_test;
    uint g_has_static;
    uint g_has_dynamic;
    uint g_mode;
};

RWStructuredBuffer<RrRay> g_rays : register(u0);
RWStructuredBuffer<uint> g_ray_state : register(u1);
RWStructuredBuffer<uint> g_lit_count : register(u2);
RWStructuredBuffer<RrHit> g_static_hits : register(u3);
RWStructuredBuffer<RrHit> g_dynamic_hits : register(u4);
RWStructuredBuffer<RtTriangle> g_static_triangles : register(u5);
RWStructuredBuffer<RtTriangle> g_dynamic_triangles : register(u6);
RWStructuredBuffer<uint4> g_hit_records : register(u11);

StructuredBuffer<SceneVertex> g_vertices : register(t7);
StructuredBuffer<uint> g_indices : register(t8);
StructuredBuffer<MaterialData> g_materials : register(t9);
StructuredBuffer<SceneInstance> g_instances : register(t10);
Texture2D g_textures[RENDER_NEW_MAX_TEXTURES] : register(t0, space1);
SamplerState g_sampler : register(s0, space2);

// ShadeSurface's opacity for the alpha test, without detail textures and blend masks.
bool PassesAlphaTest(RtTriangle tri, float2 barycentrics)
{
    SceneInstance instance = g_instances[tri.instance_index];
    MaterialData material = g_materials[instance.material_index];
    if (material.albedo_texture_id == 0)
        return true;
    if ((material.flags & (MATERIAL_ENVMAP_BASE_ALPHA | MATERIAL_SELFILLUM | MATERIAL_OPAQUE_ALPHA)) != 0)
        return true;

    SceneVertex v0 = g_vertices[instance.vertex_offset + g_indices[tri.first_index]];
    SceneVertex v1 = g_vertices[instance.vertex_offset + g_indices[tri.first_index + 1]];
    SceneVertex v2 = g_vertices[instance.vertex_offset + g_indices[tri.first_index + 2]];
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
    uint best_geometry = kHitNone;
    uint best_triangle = 0;
    if (g_has_static != 0)
    {
        RrHit h = g_static_hits[index];
        if (h.inst_id != kRrMiss)
        {
            best = g_static_triangles[h.prim_id];
            best_uv = h.uv;
            best_t = HitDistance(ray, best, h.uv);
            best_geometry = 0;
            best_triangle = h.prim_id;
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
                best_geometry = 1;
                best_triangle = h.prim_id;
                hit = true;
            }
        }
    }

    bool open = !hit || (best.flags & kTriangleSky) != 0;
    bool surface = false;
    if (!open)
    {
        uint visibility = g_instances[best.instance_index].is_visible;
        bool counts = g_mode == kModeShadow
            ? (best.flags & kTriangleWorldCaster) != 0 || visibility == kInstanceVisible || visibility == kInstanceShadowOnly
            : visibility == kInstanceVisible || visibility == kInstanceColorOnly;
        surface = counts && ((best.flags & kTriangleAlphaTest) == 0 || g_alpha_test == 0 || PassesAlphaTest(best, best_uv));
    }
    if (open || surface)
    {
        if (g_mode == kModeShadow)
        {
            if (open)
                g_lit_count[index] += 1;
        }
        else if (surface)
        {
            g_hit_records[index] = uint4(best_triangle, best_geometry, asuint(best_uv));
        }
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
