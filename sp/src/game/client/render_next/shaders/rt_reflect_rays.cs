#include "rt_common.hlsli"

// r_rendernext_rt_reflections: one mirror ray per opaque pixel whose material reflects a cubemap,
// along the envmap reflection direction the prepass took from ShadeSurface.

cbuffer g_RootConstants : register(b1)
{
    uint2 g_size;
    float g_max_distance;
    float g_normal_offset;
    float3 g_camera_origin;
    uint g_primary; // r_rendernext_rt_reflections_debug: rays from the camera through every pixel
};

Texture2D<float4> g_positions : register(t0);
Texture2D<float4> g_normals : register(t1);
Texture2D<float4> g_reflections : register(t2);
RWStructuredBuffer<RrRay> g_rays : register(u3);
RWStructuredBuffer<uint> g_ray_state : register(u4);
RWStructuredBuffer<uint4> g_hit_records : register(u5);

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    if (any(pixel >= g_size))
        return;
    uint index = pixel.y * g_size.x + pixel.x;
    g_hit_records[index] = uint4(0, kHitNone, 0, 0);

    RrRay ray;
    float4 position = g_positions[pixel];
    float4 reflection = g_reflections[pixel];
    if (position.w == 0 || (reflection.w == 0 && g_primary == 0))
    {
        // No ray (max_t < min_t).
        ray.origin = 0;
        ray.direction = float3(0, 0, 1);
        ray.min_t = 1;
        ray.max_t = -1;
        g_rays[index] = ray;
        g_ray_state[index] = kRayDone;
        return;
    }

    if (g_primary != 0)
    {
        float3 to_surface = position.xyz - g_camera_origin;
        ray.origin = g_camera_origin;
        ray.direction = normalize(to_surface);
        ray.min_t = 0;
        ray.max_t = g_max_distance;
        g_rays[index] = ray;
        g_ray_state[index] = kRayPending;
        return;
    }

    // Off the visible side of the surface by a fraction of the pixel footprint.
    float3 normal = g_normals[pixel].xyz;
    float distance = length(position.xyz - g_camera_origin);
    ray.origin = position.xyz + normal * (0.1f + g_normal_offset * distance);
    ray.direction = reflection.xyz;
    ray.min_t = 0;
    ray.max_t = g_max_distance;
    g_rays[index] = ray;
    g_ray_state[index] = kRayPending;
}
