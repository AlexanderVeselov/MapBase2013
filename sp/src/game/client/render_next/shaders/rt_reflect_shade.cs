// r_rendernext_rt_reflections: shades each reflection ray's hit with RenderNext's own ShadeSurface,
// from attributes interpolated like render_scene.vs does, with static lighting only.
#define RN_SURFACE_COMPUTE
#include "render_surface.hlsli"
#include "rt_common.hlsli"

cbuffer g_RootConstants : register(b1)
{
    uint2 g_size;
    float g_pixel_spread; // angle of one pixel, for the ray cone footprint at the hit
    uint g_debug;         // r_rendernext_rt_reflections_debug
};

StructuredBuffer<float4x4> g_scene_transforms : register(t1);
StructuredBuffer<SceneInstance> g_scene_instances : register(t2);
StructuredBuffer<uint> g_static_colors : register(t3);
StructuredBuffer<SceneVertex> g_vertices : register(t13);
StructuredBuffer<uint> g_indices : register(t14);
RWStructuredBuffer<RrRay> g_rays : register(u15);
RWStructuredBuffer<uint4> g_hit_records : register(u16);
RWStructuredBuffer<RtTriangle> g_static_triangles : register(u17);
RWStructuredBuffer<RtTriangle> g_dynamic_triangles : register(u18);
RWTexture2D<float4> g_reflection : register(u19);
Texture2D<uint2> g_raster_ids : register(t20);

float3 StaticVertexColor(SceneInstance instance, uint vertex_id)
{
    // render_scene.vs: VHV is D3DCOLOR (BGRA), overbright applied before GammaToLinear.
    uint bgra = g_static_colors[instance.static_color_offset + vertex_id];
    float3 rgb = float3((bgra >> 16) & 255, (bgra >> 8) & 255, bgra & 255);
    return pow(rgb * (2.0f / 255.0f), 2.2f);
}

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    if (any(pixel >= g_size))
        return;
    uint index = pixel.y * g_size.x + pixel.x;
    uint4 record = g_hit_records[index];
    if (record.y == kHitNone)
    {
        g_reflection[pixel] = g_debug >= 2 ? float4(0, 0, 1, 1) : 0;
        return;
    }

    RtTriangle tri;
    if (record.y == 0)
        tri = g_static_triangles[record.x];
    else
        tri = g_dynamic_triangles[record.x];
    if (g_debug == 2)
    {
        uint2 raster = g_raster_ids[pixel];
        float3 debug_color = raster.y != g_scene_instances[tri.instance_index].material_index ? float3(1, 0, 0)
            : raster.x != tri.instance_index ? float3(1, 1, 0) : float3(0, 1, 0);
        g_reflection[pixel] = float4(debug_color, 1);
        return;
    }
    if (g_debug == 3)
    {
        uint instance_count, stride;
        g_scene_instances.GetDimensions(instance_count, stride);
        float3 debug_color = float3(0, 1, 0);
        if (tri.instance_index >= instance_count)
            debug_color = float3(1, 0, 1);
        else
        {
            SceneInstance owner = g_scene_instances[tri.instance_index];
            if (tri.first_index < owner.index_offset || tri.first_index + 3 > owner.index_offset + owner.index_count)
                debug_color = float3(1, 0, 0);
            else if (owner.is_visible != 1 && owner.is_visible != 3)
                debug_color = float3(1, 1, 0);
        }
        g_reflection[pixel] = float4(debug_color, 1);
        return;
    }
    SceneInstance instance = g_scene_instances[tri.instance_index];
    MaterialData material = g_scene_materials[instance.material_index];
    RrRay ray = g_rays[index];
    float2 barycentrics = asfloat(record.zw);
    float3 w = float3(1 - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    uint3 ids = uint3(g_indices[tri.first_index], g_indices[tri.first_index + 1], g_indices[tri.first_index + 2]);
    SceneVertex a = g_vertices[instance.vertex_offset + ids.x];
    SceneVertex b = g_vertices[instance.vertex_offset + ids.y];
    SceneVertex c = g_vertices[instance.vertex_offset + ids.z];

    float3 e1 = tri.v1 - tri.v0;
    float3 e2 = tri.v2 - tri.v0;
    float3 geometric_normal = normalize(cross(e1, e2));
    bool skinned = instance.bone_count > 0 && instance.bone_offset != 0xFFFFFFFFu;

    PSInput input;
    input.position = float4(pixel + 0.5f, 0, 1);
    input.world_position = tri.v0 * w.x + tri.v1 * w.y + tri.v2 * w.z;
    input.texcoord = a.uv * w.x + b.uv * w.y + c.uv * w.z;
    input.lightmap_texcoord = a.lightmap_uv * w.x + b.lightmap_uv * w.y + c.lightmap_uv * w.z;
    input.blend_weight = a.blend_weight * w.x + b.blend_weight * w.y + c.blend_weight * w.z;
    input.material_index = instance.material_index;
    input.lightmap_index = instance.lightmap_index;
    input.ambient_cube_offset = instance.ambient_cube_offset;
    input.modulation = instance.color;
    input.local_cubemap = instance.local_cubemap;
    input.curr_clip_position = 0;
    input.prev_clip_position = 0;
    if (skinned)
    {
        // The triangle is already skinned; its bind pose attributes are not.
        input.normal = geometric_normal;
        input.tangent = 0;
    }
    else
    {
        float3x3 model = (float3x3)g_scene_transforms[instance.transform_index];
        float3 normal = a.normal * w.x + b.normal * w.y + c.normal * w.z;
        float3 tangent = a.tangent.xyz * w.x + b.tangent.xyz * w.y + c.tangent.xyz * w.z;
        input.normal = normalize(mul(normal, model));
        input.tangent = float4(mul(tangent, model), a.tangent.w);
    }
    // Seen from behind (two-sided materials): shade the side the ray reached.
    bool front_face = dot(geometric_normal, ray.direction) < 0;
    if (!front_face)
    {
        input.normal = -input.normal;
        geometric_normal = -geometric_normal;
    }

    // render_scene.vs vertex lighting, without the dynamic lights.
    input.color = 1.0f;
    input.lighting_kind = 0;
    if (instance.static_color_offset != 0xFFFFFFFFu)
    {
        input.color = StaticVertexColor(instance, ids.x) * w.x + StaticVertexColor(instance, ids.y) * w.y
            + StaticVertexColor(instance, ids.z) * w.z;
        input.lighting_kind = 1;
    }
    else if (instance.ambient_cube_offset != 0xFFFFFFFFu)
    {
        input.color = SampleAmbientCube(instance.ambient_cube_offset, input.normal);
        if (material.bump_texture_id == 0 && (material.flags & (MATERIAL_PHONG | MATERIAL_UNLIT)) == 0)
        {
            float3 unused = 0.0f;
            input.color += EvaluateModelLocalLights(instance.ambient_cube_offset, input.world_position,
                input.normal, (material.flags & MATERIAL_HALF_LAMBERT) != 0, false, 0.0f, 1.0f, unused);
        }
        input.lighting_kind = 2;
    }

    if (g_debug == 4)
    {
        uint cube_count, static_count, stride;
        g_scene_ambient_cubes.GetDimensions(cube_count, stride);
        g_static_colors.GetDimensions(static_count, stride);
        float3 debug_color = input.lighting_kind == 0 ? float3(1, 0, 0)
            : input.lighting_kind == 1 ? float3(0, 1, 0) : float3(0, 0, 1);
        if (instance.ambient_cube_offset != 0xFFFFFFFFu && (instance.ambient_cube_offset + 6 > cube_count
                || g_scene_ambient_cubes[instance.ambient_cube_offset].w > 16.0f
                || instance.ambient_cube_offset + 6 + 4 * (uint)g_scene_ambient_cubes[instance.ambient_cube_offset].w > cube_count))
            debug_color = 1;
        if (instance.static_color_offset != 0xFFFFFFFFu && instance.static_color_offset + max(ids.x, max(ids.y, ids.z)) >= static_count)
            debug_color = 1;
        g_reflection[pixel] = float4(debug_color, 1);
        return;
    }

    // Ray cone footprint: the pixel's spread over the camera ray and the reflected ray. The triangle's
    // edges scaled to it stand in for the screen space derivatives, which keeps texture filtering and
    // the tangent frame consistent.
    float t = dot(input.world_position - ray.origin, ray.direction);
    float footprint = (length(ray.origin - g_camera_origin) + max(t, 0.0f)) * g_pixel_spread;
    float scale = footprint * rsqrt(max(length(e1) * length(e2), 1e-12f));
    s_position_x = e1 * scale;
    s_position_y = e2 * scale;
    s_uv_x = (b.uv - a.uv) * scale;
    s_uv_y = (c.uv - a.uv) * scale;

    s_reflection_hit = true;
    float4 color = ShadeSurface(input, true, front_face);
    g_reflection[pixel] = float4(max(color.rgb, 0.0f), 1.0f);
}
