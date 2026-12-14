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
    uint g_instance_count;
    uint g_debug;
    uint g_coverage_samples;
    float g_pixel_spread;
    float2 g_padding;
    float3 g_camera_origin;
};

// First field of CameraCB, in the same row-vector convention as render_scene.vs.
cbuffer ResolveCamera : register(b12)
{
    float4x4 g_view_projection;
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

#include "material_sampling.hlsli"

// Project the triangle's two world edges at the hit and invert their screen-space
// Jacobian. This also works for triangles crossing the near plane.
void PrimaryGradients(float3 hit, float3 e1, float3 e2, float2 uv1, float2 uv2,
    out float2 dx, out float2 dy)
{
    dx = dy = 0;
    float4 p = mul(float4(hit, 1), g_view_projection);
    if (p.w <= 1e-5f)
        return;
    float4 a = mul(float4(e1, 0), g_view_projection);
    float4 b = mul(float4(e2, 0), g_view_projection);
    float2 scale = float2(0.5f, -0.5f) * g_size / p.w;
    float2 u = (a.xy - (p.xy / p.w) * a.w) * scale;
    float2 v = (b.xy - (p.xy / p.w) * b.w) * scale;
    float det = u.x * v.y - u.y * v.x;
    if (abs(det) < 1e-8f)
        return;
    dx = (uv1 * v.y - uv2 * u.y) / det;
    dy = (uv2 * u.x - uv1 * v.x) / det;
}

bool PassesAlphaTest(RtTriangle tri, float2 barycentrics, RrRay ray, float t)
{
    SceneInstance instance = g_instances[tri.instance_index];
    MaterialData material = g_materials[instance.material_index];
    SceneVertex v0 = g_vertices[instance.vertex_offset + g_indices[tri.first_index]];
    SceneVertex v1 = g_vertices[instance.vertex_offset + g_indices[tri.first_index + 1]];
    SceneVertex v2 = g_vertices[instance.vertex_offset + g_indices[tri.first_index + 2]];
    float3 weights = float3(1 - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    float2 uv = v0.uv * weights.x + v1.uv * weights.y + v2.uv * weights.z;

    float4 base, detail;
    float blend, base_alpha;
    bool model = instance.bone_count > 0 || instance.static_color_offset != 0xFFFFFFFFu
        || instance.ambient_cube_offset != 0xFFFFFFFFu || instance.use_coverage != 0;
    float2 dx = 0, dy = 0;
    if (g_mode == kModeReflection)
    {
        float3 e1 = tri.v1 - tri.v0, e2 = tri.v2 - tri.v0;
        float2 uv1 = v1.uv - v0.uv, uv2 = v2.uv - v0.uv;
        if (g_debug == 1 || g_debug == 2)
            PrimaryGradients(ray.origin + t * ray.direction, e1, e2, uv1, uv2, dx, dy);
        else
        {
            float footprint = (length(ray.origin - g_camera_origin) + max(t, 0.0f)) * g_pixel_spread;
            float scale = footprint * rsqrt(max(length(e1) * length(e2), 1e-12f));
            dx = uv1 * scale;
            dy = uv2 * scale;
        }
    }
    float alpha = SampleLayers(material, uv, dx, dy, dot(weights, float3(v0.blend_weight, v1.blend_weight, v2.blend_weight)),
        model, false, base, detail, blend, base_alpha);
    if (g_mode == kModeReflection && instance.use_coverage != 0 && g_coverage_samples > 1)
        return round(saturate(alpha) * g_coverage_samples) == g_coverage_samples;
    return alpha >= AlphaThreshold(material);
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
    if (!open && best.instance_index >= g_instance_count)
    {
        // Keep invalid owners for the diagnostic pass only. Never fetch their material or alpha.
        surface = g_mode == kModeReflection && g_debug >= 2;
        open = !surface;
    }
    else if (!open)
    {
        uint visibility = g_instances[best.instance_index].is_visible;
        bool counts = g_mode == kModeShadow
            ? (best.flags & kTriangleWorldCaster) != 0 || visibility == kInstanceVisible || visibility == kInstanceShadowOnly
            : visibility == kInstanceVisible || visibility == kInstanceColorOnly;
        if (counts && g_mode == kModeReflection)
        {
            SceneInstance owner = g_instances[best.instance_index];
            // Source/D3D front faces wind clockwise. Shadow rays remain two-sided.
            bool front = dot(cross(best.v2 - best.v0, best.v1 - best.v0), ray.direction) < 0;
            counts = owner.color.a >= 1 && (front || (g_materials[owner.material_index].flags & MATERIAL_NO_CULL));
        }
        surface = counts && ((best.flags & kTriangleAlphaTest) == 0 || g_alpha_test == 0 || PassesAlphaTest(best, best_uv, ray, best_t));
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
