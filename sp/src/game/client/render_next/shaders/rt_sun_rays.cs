#include "rt_sun_common.hlsli"

// r_dynamic_shadows 2: one shadow ray per pixel toward a point on the sun's disk (VRAD's SunSpreadAngle),
// for RadeonRays to intersect. Called once for each ray of the pixel.

cbuffer g_RootConstants : register(b1)
{
    float3 g_to_sun;          // normalized, toward the sun
    float g_sun_extent;       // sin(SunSpreadAngle): disk radius at unit distance, as in VRAD
    float3 g_sun_tangent;
    uint g_ray_count;
    float3 g_sun_bitangent;
    uint g_ray_index;
    uint2 g_size;
    float g_max_distance;
    uint g_frame_index;
    float3 g_camera_origin;
    float g_normal_offset;
};

Texture2D<float4> g_positions : register(t0);
Texture2D<float4> g_normals : register(t1);
RWStructuredBuffer<RrRay> g_rays : register(u2);
RWStructuredBuffer<uint> g_ray_state : register(u3);
RWStructuredBuffer<uint> g_lit_count : register(u4);

uint Hash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352d;
    x ^= x >> 15;
    x *= 0x846ca68b;
    x ^= x >> 16;
    return x;
}

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    if (any(pixel >= g_size))
        return;
    uint index = pixel.y * g_size.x + pixel.x;
    if (g_ray_index == 0)
        g_lit_count[index] = 0;

    RrRay ray;
    float4 position = g_positions[pixel];
    if (position.w == 0)
    {
        // Nothing opaque drawn here: lit, and no ray (max_t < min_t).
        ray.origin = 0;
        ray.direction = float3(0, 0, 1);
        ray.min_t = 1;
        ray.max_t = -1;
        g_rays[index] = ray;
        g_ray_state[index] = kRayDone;
        g_lit_count[index] += 1;
        return;
    }

    float3 normal = g_normals[pixel].xyz;
    // Start on the sun's side of the surface; faces turned away are dark from their shading anyway.
    if (dot(normal, g_to_sun) < 0)
        normal = -normal;
    // Offset by a fraction of the pixel footprint, which grows with the distance to the camera.
    float distance = length(position.xyz - g_camera_origin);
    ray.origin = position.xyz + normal * (0.1f + g_normal_offset * distance);

    // Vogel disk over the sun, rotated per pixel and frame so TAA integrates the penumbra.
    float3 direction = g_to_sun;
    if (g_sun_extent > 0)
    {
        uint ray_count = max(g_ray_count, 1u);
        float rotation = (Hash(pixel.x + pixel.y * 4099u + g_frame_index * 7919u * 4099u) & 0xFFFFu)
            * (6.2831853f / 65536.0f);
        float radius = sqrt((g_ray_index + 0.5f) / ray_count) * g_sun_extent;
        float angle = g_ray_index * 2.3999632f + rotation;
        direction = normalize(g_to_sun + (g_sun_tangent * cos(angle) + g_sun_bitangent * sin(angle)) * radius);
    }
    ray.direction = direction;
    ray.min_t = 0;
    ray.max_t = g_max_distance;
    g_rays[index] = ray;
    g_ray_state[index] = kRayPending;
}
