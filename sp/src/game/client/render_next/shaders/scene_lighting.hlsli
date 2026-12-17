#include "surface_material.hlsli"

cbuffer CameraCB : register(b0)
{
    float4x4 g_view_projection;
    float4x4 g_prev_view_projection;
    uint g_shadow_light_count;
    uint g_fog_mode;
    float g_fog_start;
    float g_fog_end;
    float3 g_fog_color;
    float g_fog_z;
    float3 g_camera_origin;
    float g_fog_max_density;
    uint g_dynamic_light_count;
    uint g_directional_light_count;
    float g_linear_tone_scale;
    uint g_coverage_samples;
    float2 g_jitter_ndc;
    uint g_fullbright; // mat_fullbright: 1 = no lighting, 2 = lighting only (grey albedo)
    float g_fog_depth_bias;
    float3 g_camera_forward;
    float g_fog_depth_scale;
    uint g_sun_shadow_mode; // 0: baked sun, 1: cascaded shadow maps, 2: ray traced visibility mask
    uint g_rt_reflections;  // 1: the opaque pass reads ray traced reflections instead of the cubemaps
    uint g_hdr_output;       // HDR linear scene color before post-processing
    uint g_local_flags;      // low 16 bits: light count, bit 16: visualize shadow loss
    // The player's flashlight (flashlight.hlsli).
    float4x4 g_flashlight_matrix;      // world to Source's flashlight texture space, row vectors
    float3 g_flashlight_origin;
    uint g_flashlight_flags;           // bit 0: on, bit 1: shadows
    float4 g_flashlight_attenuation;   // constant, linear, quadratic, far
    float3 g_flashlight_color;
    uint g_flashlight_texture;         // cookie in g_textures
    float g_flashlight_shadow_atten;
    float g_flashlight_filter;         // PCF disk radius in texture space
    uint g_flashlight_slot;            // its shadow matrix in g_cascades
    float g_clip_z;                    // Source's height clip (g_clip_sign)
    // View models (RenderInstance::kViewModel): world to clip with the view model field of view and
    // z range, this frame and the last.
    float4x4 g_view_model_view_projection;
    float4x4 g_prev_view_model_view_projection;
    float g_clip_sign;                 // 1: geometry below g_clip_z is clipped (water reflection), -1: above (refraction)
    // The Water shader: its reflection tint scale (4 where the reflection holds Source's 1/4
    // overbright) and the water overbright factor of BLURRY_REFRACT.
    float g_water_reflect_scale;
    float g_water_overbright;
    float g_time;                      // the host's current time in seconds

};

uint LocalLightCount() { return g_local_flags & 65535u; }

StructuredBuffer<MaterialData> g_scene_materials : register(t8);

struct RuntimeLight
{
    float3 position;
    float radius;
    float3 color;
    uint flags;
    float3 direction;
    float outer_cos;
    float inner_cos;
    float min_light;
};
StructuredBuffer<RuntimeLight> g_runtime_lights : register(t12);

// Model lighting state (source_model_manager.cpp AppendAmbientCube): 6 ambient cube faces, the
// first one's w holding the local light count. The third w is a relative
// offset to a second block excluding local direct, the fourth marks leaf
// ambient containing emitters. Each block ends with 4 float4 per local light:
// color.rgb + type (0 point, 1 spot, 2 directional), position + spot falloff exponent,
// direction + cos(outer), attenuation (constant, linear, quadratic) + 1 / (cos(inner) - cos(outer)).
StructuredBuffer<float4> g_scene_ambient_cubes : register(t5);

#ifndef RN_MATERIAL_LIGHT_TERMS
// Vertex lighting has no warps or rim terms (render_surface.hlsli has the per-pixel ones).
float3 LightDiffuse(float cosine, bool half_lambert)
{
    float result = saturate(half_lambert ? cosine * 0.5f + 0.5f : cosine);
    return half_lambert ? result * result : result;
}

float3 LightSpecular(float3 normal, float3 to_light, float3 eye_reflection, float exponent, float3 color)
{
    float l_dot_r = saturate(dot(eye_reflection, to_light));
    return (exponent > 0.0f ? pow(l_dot_r, exponent) : 1.0f) * (color * saturate(dot(normal, to_light)));
}
#endif

// common_vs_fxc.h VertexAttenInternal and CosineTermInternal for one local light; light_color is
// its attenuated color.
float3 EvaluateModelLocalLight(uint light_offset, float3 position, float3 normal, bool half_lambert,
    out float3 to_light, out float3 light_color)
{
    float4 color_type = g_scene_ambient_cubes[light_offset];
    uint light_id = (uint)color_type.w >> 2;
    color_type.w = (uint)color_type.w & 3;
    float4 position_falloff = g_scene_ambient_cubes[light_offset + 1];
    float4 direction_outer = g_scene_ambient_cubes[light_offset + 2];
    float4 attenuation = g_scene_ambient_cubes[light_offset + 3];

    float atten = 1.0f;
    if (color_type.w == 2.0f)
    {
        to_light = -direction_outer.xyz;
    }
    else
    {
        float3 delta = position_falloff.xyz - position;
        float distance_squared = max(dot(delta, delta), 1e-6f);
        float inverse_distance = rsqrt(distance_squared);
        to_light = delta * inverse_distance;
        float3 distance_terms = float3(1.0f, distance_squared * inverse_distance, distance_squared);
        atten = 1.0f / dot(attenuation.xyz, distance_terms);
        if (color_type.w == 1.0f)
        {
            float spot = (dot(direction_outer.xyz, -to_light) - direction_outer.w) * attenuation.w;
            atten *= saturate(pow(max(0.0001f, spot), position_falloff.w));
        }
    }

#ifdef RN_LOCAL_SHADOWS
    if (light_id && LocalLightCount())
    {
        atten = ModelFalloff(light_id,position,s_local_plane_normal,to_light);
    }
#endif
    light_color = color_type.rgb * atten;
    return light_color * LightDiffuse(dot(normal, to_light), half_lambert);
}

float3 EvaluateModelLocalLights(uint cube_offset, float3 position, float3 normal, bool half_lambert,
    bool phong, float3 eye_reflection, float phong_exponent, inout float3 specular)
{
    float3 diffuse = 0.0f;
    uint count = (uint)g_scene_ambient_cubes[cube_offset].w;
    [loop]
    for (uint i = 0; i < count; ++i)
    {
        float3 to_light, light_color;
        diffuse += EvaluateModelLocalLight(cube_offset + 6 + i * 4, position, normal, half_lambert, to_light,
            light_color);
        if (phong)
            specular += LightSpecular(normal, to_light, eye_reflection, phong_exponent, light_color);
    }
    return diffuse;
}

// gl_lightmap.cpp applies no additional Lambert term to flat BSP luxels.
float WorldLightFalloff(float distance_squared, float radius_squared, float min_light)
{
    if (distance_squared >= radius_squared)
        return 0;
    float scale = distance_squared > 0 ? min_light * radius_squared / distance_squared : 1.0f;
    return min(2.0f, scale * (1.0f - distance_squared / radius_squared));
}

float3 EvaluateDynamicLights(float3 position, float3 normal, float3 eye_reflection, uint lighting_kind,
    bool half_lambert, bool phong, float phong_exponent, out float3 specular)
{
    float3 diffuse = 0.0f;
    specular = 0.0f;
    uint skip_flag = lighting_kind == 0 ? 1u : 2u; // DLIGHT_NO_WORLD/MODEL_ILLUMINATION
    [loop]
    for (uint i = 0; i < g_dynamic_light_count; ++i)
    {
        RuntimeLight light = g_runtime_lights[i];
        float3 delta = light.position - position;
        float distance_squared = dot(delta, delta);
        float radius_squared = light.radius * light.radius;
        if ((light.flags & skip_flag) != 0 || distance_squared >= radius_squared || (lighting_kind != 0 && distance_squared < 1e-8f))
            continue;

        float3 to_light = delta * rsqrt(max(distance_squared, 1e-8f));
        float cosine = dot(normal, to_light);
        float edge = 1.0f - distance_squared / radius_squared;
        float spot = 1.0f;
        if (light.outer_cos > -1.0f)
        {
            float cone = dot(-to_light, light.direction);
            spot = saturate((cone - light.outer_cos) / max(light.inner_cos - light.outer_cos, 1e-4f));
        }
        // The studio ambient cube already comes from the engine's model light cache.
        if (lighting_kind == 0)
            diffuse += light.color * (WorldLightFalloff(distance_squared, radius_squared, light.min_light) * spot);
        else if (lighting_kind != 2)
            diffuse += light.color * (edge * spot) * LightDiffuse(cosine, half_lambert);
        // Only models take a highlight from these lights.
        if (phong && lighting_kind != 0)
            specular += LightSpecular(normal, to_light, eye_reflection, phong_exponent, light.color * (edge * spot));
    }

    return diffuse;
}
