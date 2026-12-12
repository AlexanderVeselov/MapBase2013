struct PSInput
{
    float4 position : SV_POSITION;
    float3 normal : NORMAL;
    float2 texcoord : TEXCOORD0;
    float2 lightmap_texcoord : TEXCOORD1;
    uint material_index : TEXCOORD2;
    float3 color : TEXCOORD3;
    float4 curr_clip_position : TEXCOORD4;
    float4 prev_clip_position : TEXCOORD5;
    float3 world_position : TEXCOORD6;
    nointerpolation uint lighting_kind : TEXCOORD7;
    nointerpolation uint lightmap_index : TEXCOORD8;
    float blend_weight : TEXCOORD9;
    nointerpolation uint ambient_cube_offset : TEXCOORD10;
    nointerpolation float3 modulation : TEXCOORD11;
};

static const uint RENDER_NEW_MAX_TEXTURES = 2048;
static const uint RENDER_NEXT_MAX_SHADOWMAPS = 4;

#include "surface_material.hlsli"

struct Light
{
    float3 direction;
    uint shadowmap_index;
    float3 radiance;
};

struct FaceLightmap
{
    uint styles;
    uint samples_per_style;
    float direction_stride;
    float style_stride;
};

StructuredBuffer<FaceLightmap> g_face_lightmaps : register(t10);
StructuredBuffer<float> g_light_styles : register(t11);
StructuredBuffer<float4> g_scene_ambient_cubes : register(t5);

struct RuntimeLight
{
    float3 position;
    float radius;
    float3 color;
    uint flags;
    float3 direction;
    float outer_cos;
    float inner_cos;
};
StructuredBuffer<RuntimeLight> g_runtime_lights : register(t12);

Texture2D g_textures[RENDER_NEW_MAX_TEXTURES] : register(t0, space1);
Texture2D g_lightmap : register(t0, space3);
Texture2D<float> g_shadowmaps[RENDER_NEXT_MAX_SHADOWMAPS] : register(t0, space4);
StructuredBuffer<Light> g_scene_lights : register(t7);
StructuredBuffer<MaterialData> g_scene_materials : register(t8);
StructuredBuffer<float4x4> g_shadow_matrices : register(t9);
SamplerState g_sampler : register(s0, space2);
SamplerState g_lightmap_sampler : register(s1, space2);
SamplerComparisonState g_shadowmap_sampler : register(s2, space2);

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
};

float3 SrgbToLinear(float3 color)
{
    float3 use_linear = step(color, float3(0.04045f, 0.04045f, 0.04045f));
    float3 linear_low = color / 12.92f;
    float3 linear_high = pow((color + 0.055f) / 1.055f, 2.4f);
    return lerp(linear_high, linear_low, use_linear);
}

float3 LinearToSrgb(float3 color)
{
    color = saturate(color);
    float3 use_linear = step(color, float3(0.0031308f, 0.0031308f, 0.0031308f));
    float3 srgb_low = color * 12.92f;
    float3 srgb_high = 1.055f * pow(color, 1.0f / 2.4f) - 0.055f;
    return lerp(srgb_high, srgb_low, use_linear);
}

float EvaluateDirectionalShadowVisibility(Light light, float3 world_position, float diffuse)
{
    if (light.shadowmap_index >= RENDER_NEXT_MAX_SHADOWMAPS)
    {
        return 1.0f;
    }

    uint shadowmap_index = NonUniformResourceIndex(light.shadowmap_index);
    float4 shadow_clip_position = mul(float4(world_position, 1.0f), g_shadow_matrices[shadowmap_index]);
    float inverse_w = rcp(max(abs(shadow_clip_position.w), 1e-6f));
    float3 shadow_ndc = shadow_clip_position.xyz * inverse_w;
    float2 shadow_uv = float2(shadow_ndc.x, -shadow_ndc.y) * 0.5f + 0.5f;
    if (shadow_uv.x <= 0.0f || shadow_uv.x >= 1.0f || shadow_uv.y <= 0.0f || shadow_uv.y >= 1.0f)
    {
        return 1.0f;
    }

    float shadow_depth = shadow_ndc.z;
    if (shadow_depth <= 0.0f || shadow_depth >= 1.0f)
    {
        return 1.0f;
    }

    float shadow_bias = max(0.0005f, 0.0025f * (1.0f - diffuse));

    return g_shadowmaps[shadowmap_index].SampleCmpLevelZero(g_shadowmap_sampler, shadow_uv, shadow_depth - shadow_bias);
}

float3 EvaluateShadowedModelLighting(float3 world_position, float3 normal)
{
    float3 radiance = 0.0f;
    [loop]
    for (uint i = 0; i < g_shadow_light_count; ++i)
    {
        Light light = g_scene_lights[i];
        if (light.shadowmap_index < RENDER_NEXT_MAX_SHADOWMAPS)
        {
            float diffuse = saturate(dot(normal, normalize(-light.direction)));
            if (diffuse > 0.0f)
                radiance += light.radiance * diffuse * EvaluateDirectionalShadowVisibility(light, world_position, diffuse);
        }
    }
    return radiance;
}

static const float3 kBumpBasis[3] = {
    float3(0.81649661f, 0.0f, 0.57735026f),
    float3(-0.40824834f, 0.70710677f, 0.57735026f),
    float3(-0.40824822f, -0.70710683f, 0.57735026f)
};

float4 SampleMaterial(uint texture_id, float4 rows[2], float2 uv, float2 uv_x, float2 uv_y)
{
    float2 coordinates = TransformMaterialUV(uv, rows);
    float2 dx = float2(dot(rows[0].xy, uv_x), dot(rows[1].xy, uv_x));
    float2 dy = float2(dot(rows[0].xy, uv_y), dot(rows[1].xy, uv_y));
    return g_textures[NonUniformResourceIndex(texture_id)].SampleGrad(g_sampler, coordinates, dx, dy);
}

float4 ApplyDetail(float4 base, float4 detail, uint mode, float factor)
{
    switch (mode)
    {
    case 0: base.rgb *= lerp(1.0f, 2.0f * detail.rgb, factor); break;
    case 1: base.rgb += factor * detail.rgb; break;
    case 2: base.rgb = lerp(base.rgb, detail.rgb, factor * detail.a); break;
    case 3: base = lerp(base, detail, factor); break;
    case 4:
        base.rgb = lerp(base.rgb, detail.rgb, factor * (1.0f - base.a));
        base.a = detail.a;
        break;
    case 7: base.rgb *= lerp(1.0f, 2.0f * lerp(detail.r, detail.a, base.a), factor); break;
    case 8: base = lerp(base, base * detail, factor); break;
    case 9: base.a *= lerp(1.0f, detail.a, factor); break;
    case 11: base.rgb *= dot(detail.rgb, float3(0.6666667f, 0.6666667f, 0.6666667f)); break;
    }
    return base;
}

float3 ReadBakedLight(float2 uv, FaceLightmap face, float3 weights, bool use_bump)
{
    if ((face.styles & 255u) == 255u)
        return 1.0f;

    float3 sum = 0.0f;
    [loop]
    for (uint slot = 0; slot < 4; ++slot)
    {
        uint style = (face.styles >> (slot * 8)) & 255u;
        if (style == 255u)
            break;

        float intensity = g_light_styles[style];
        if (intensity == 0.0f)
            continue;

        float2 sample_uv = uv + float2(0, face.style_stride * slot);
        if (use_bump && face.samples_per_style == 4)
        {
            [unroll]
            for (int i = 0; i < 3; ++i)
            {
                float2 bump_uv = sample_uv + float2(face.direction_stride * (i + 1), 0);
                sum += g_lightmap.SampleLevel(g_lightmap_sampler, bump_uv, 0).rgb * (intensity * weights[i]);
            }
        }
        else
        {
            sum += intensity * g_lightmap.SampleLevel(g_lightmap_sampler, sample_uv, 0).rgb;
        }
    }

    return sum;
}

float3 ApplyTangentNormal(float3 normal, float3 tangent_normal, float3 position_x, float3 position_y,
    float2 uv_x, float2 uv_y)
{
    float determinant = uv_x.x * uv_y.y - uv_x.y * uv_y.x;
    float3 tangent = position_x * uv_y.y - position_y * uv_x.y;
    tangent -= normal * dot(normal, tangent);
    float tangent_length = dot(tangent, tangent);
    if (abs(determinant) < 1e-10f || tangent_length < 1e-10f)
        return normal;

    float3 bitangent = (position_y * uv_x.x - position_x * uv_y.x) * sign(determinant);
    tangent *= sign(determinant) * rsqrt(tangent_length);
    float3 ortho_bitangent = cross(normal, tangent);
    ortho_bitangent *= sign(dot(ortho_bitangent, bitangent));
    return normalize(tangent * tangent_normal.x + ortho_bitangent * tangent_normal.y + normal * tangent_normal.z);
}

float3 SampleAmbientCube(uint offset, float3 normal)
{
    uint3 opposite = uint3(normal < 0.0f);
    float3 weights = normal * normal;
    return weights.x * g_scene_ambient_cubes[offset + opposite.x].rgb
        + weights.y * g_scene_ambient_cubes[offset + 2 + opposite.y].rgb
        + weights.z * g_scene_ambient_cubes[offset + 4 + opposite.z].rgb;
}

float3 SampleReflection(uint texture_id, float3 direction)
{
    float3 axis = abs(direction);
    uint face;
    float2 face_uv;
    if (axis.x >= axis.y && axis.x >= axis.z)
    {
        face = direction.x >= 0.0f ? 0u : 1u;
        face_uv = float2(face == 0 ? -direction.z : direction.z, -direction.y) / axis.x;
    }
    else if (axis.y >= axis.z)
    {
        face = direction.y >= 0.0f ? 2u : 3u;
        face_uv = float2(direction.x, face == 2 ? direction.z : -direction.z) / axis.y;
    }
    else
    {
        face = direction.z >= 0.0f ? 4u : 5u;
        face_uv = float2(face == 4 ? direction.x : -direction.x, -direction.y) / axis.z;
    }

    uint width, height, mip_count;
    uint index = NonUniformResourceIndex(texture_id);
    g_textures[index].GetDimensions(0, width, height, mip_count);
    float2 uv = face_uv * 0.5f + 0.5f;
    float footprint = 0.5f * height * max(length(ddx(direction)), length(ddy(direction)));
    float mip = clamp(log2(max(footprint, 1.0f)), 0.0f, mip_count - 1.0f);
    // Clamp to the face footprint so adjacent faces in the strip cannot bleed into the sample.
    float inset = 0.5f * exp2(ceil(mip)) / height;
    uv = clamp(uv, inset, 1.0f - inset);
    uv.x = (uv.x + face) / 8.0f;
    return SrgbToLinear(g_textures[index].SampleLevel(g_sampler, uv, mip).rgb);
}

float3 CorrectReflectionParallax(float3 reflection, float3 position, MaterialData material)
{
    float4 world_position = float4(position, 1.0f);
    float3 box_position = float3(dot(world_position, material.envmap_bounds[0]),
        dot(world_position, material.envmap_bounds[1]), dot(world_position, material.envmap_bounds[2]));
    float3 box_direction = float3(dot(reflection, material.envmap_bounds[0].xyz),
        dot(reflection, material.envmap_bounds[1].xyz), dot(reflection, material.envmap_bounds[2].xyz));
    float3 sign_dir = lerp(-1.0f, 1.0f, step(0.0f, box_direction));
    float3 reciprocals = sign_dir / max(abs(box_direction), 1e-6f);
    float3 exit = max((1.0f - box_position) * reciprocals, (-1.0f - box_position) * reciprocals);
    float distance_to_exit = min(exit.x, min(exit.y, exit.z));
    return normalize(position + reflection * distance_to_exit - material.envmap_origin);
}

float3 EvaluateDynamicLights(float3 position, float3 normal, float3 eye_reflection, uint lighting_kind,
    bool phong, float phong_exponent, out float3 specular)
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
        if ((light.flags & skip_flag) != 0 || distance_squared >= radius_squared || distance_squared < 1e-8f)
            continue;

        float3 to_light = delta * rsqrt(distance_squared);
        float attenuation = (1.0f - distance_squared / radius_squared) * saturate(dot(normal, to_light));
        if (light.outer_cos > -1.0f)
        {
            float cone = dot(-to_light, light.direction);
            attenuation *= saturate((cone - light.outer_cos) / max(light.inner_cos - light.outer_cos, 1e-4f));
        }
        float3 radiance = light.color * attenuation;
        // The studio ambient cube already comes from the engine's model light cache.
        if (lighting_kind == 0)
            diffuse += radiance;
        if (phong)
            specular += radiance * pow(saturate(dot(eye_reflection, to_light)), phong_exponent);
    }

    return diffuse;
}

float3 EvaluateDirectionalPhong(float3 position, float3 normal, float3 eye_reflection, float exponent)
{
    float3 specular = 0.0f;
    [loop]
    for (uint i = 0; i < g_directional_light_count; ++i)
    {
        Light light = g_scene_lights[i];
        float3 to_light = normalize(-light.direction);
        float diffuse = saturate(dot(normal, to_light));
        if (diffuse > 0.0f)
        {
            float spec = pow(saturate(dot(eye_reflection, to_light)), exponent);
            specular += light.radiance * diffuse * spec * EvaluateDirectionalShadowVisibility(light, position, diffuse);
        }
    }
    return specular;
}

float4 ShadeSurface(PSInput input)
{
    MaterialData material = g_scene_materials[input.material_index];
    float2 uv = input.texcoord;
    float2 uv_x = ddx(uv);
    float2 uv_y = ddy(uv);
    float3 position_x = ddx(input.world_position);
    float3 position_y = ddy(input.world_position);

    float4 base = SampleMaterial(material.albedo_texture_id, material.base_transform, uv, uv_x, uv_y);
    base.rgb = SrgbToLinear(base.rgb);
    float blend_weight = saturate(input.blend_weight);
    [branch]
    if (material.albedo2_texture_id != 0)
    {
        if (material.blend_mask_id != 0)
        {
            float2 mask = SampleMaterial(material.blend_mask_id, material.blend_mask_transform, uv, uv_x, uv_y).rg;
            blend_weight = smoothstep(mask.g - mask.r, mask.g + max(mask.r, 1.0f / 255.0f), blend_weight);
        }
        float4 layer = SampleMaterial(material.albedo2_texture_id, material.base2_transform, uv, uv_x, uv_y);
        layer.rgb = SrgbToLinear(layer.rgb);
        base = lerp(base, layer, blend_weight);
    }

    float selfillum = base.a;
    float4 detail = 1.0f;
    [branch]
    if (material.detail_texture_id != 0)
    {
        detail = SampleMaterial(material.detail_texture_id, material.detail_transform, uv, uv_x, uv_y);
        if (material.detail_mode == 1 || material.detail_mode == 2 || material.detail_mode == 3
            || material.detail_mode == 5 || material.detail_mode == 6)
        {
            detail.rgb = SrgbToLinear(detail.rgb);
        }
        detail.rgb *= material.detail_tint;
        base = ApplyDetail(base, detail, material.detail_mode, material.detail_factor);
    }

    if (material.alpha_test != 0)
        clip(base.a - material.alpha_test_reference);

    float3 lighting = 1.0f;
    float3 normal = normalize(input.normal);
    float normal_alpha = 1.0f;
    float3 phong_color = 0.0f;
    [branch]
    if ((material.flags & MATERIAL_UNLIT) == 0)
    {
        float3 bump_weights = 1.0f / 3.0f;
        bool use_bump = material.bump_texture_id != 0;
        [branch]
        if (use_bump)
        {
            float4 bump_sample = SampleMaterial(material.bump_texture_id, material.bump_transform, uv, uv_x, uv_y);
            if (material.bump2_texture_id != 0)
            {
                float4 second = SampleMaterial(material.bump2_texture_id, material.bump2_transform, uv, uv_x, uv_y);
                bump_sample = lerp(bump_sample, second, blend_weight);
            }
            float3 bump = bump_sample.rgb;
            normal_alpha = bump_sample.a;

            float3 tangent_normal;
            if ((material.flags & MATERIAL_SSBUMP) != 0)
            {
                bump_weights = bump;
                tangent_normal = normalize(bump.x * kBumpBasis[0] + bump.y * kBumpBasis[1] + bump.z * kBumpBasis[2]);
            }
            else
            {
                tangent_normal = normalize(bump * 2.0f - 1.0f);
                bump_weights = saturate(float3(dot(tangent_normal, kBumpBasis[0]), dot(tangent_normal, kBumpBasis[1]),
                    dot(tangent_normal, kBumpBasis[2])));
                bump_weights *= bump_weights;
                if (material.detail_mode == 10 && material.detail_texture_id != 0)
                    bump_weights *= 2.0f * detail.rgb;
                bump_weights /= max(dot(bump_weights, float3(1, 1, 1)), 1e-5f);
            }

            float2 bump_x = float2(dot(material.bump_transform[0].xy, uv_x), dot(material.bump_transform[1].xy, uv_x));
            float2 bump_y = float2(dot(material.bump_transform[0].xy, uv_y), dot(material.bump_transform[1].xy, uv_y));
            normal = ApplyTangentNormal(normal, tangent_normal, position_x, position_y, bump_x, bump_y);
        }

        [branch]
        if (input.lighting_kind == 0)
        {
            lighting = ReadBakedLight(input.lightmap_texcoord, g_face_lightmaps[input.lightmap_index], bump_weights,
                use_bump && (material.flags & MATERIAL_NO_DIFFUSE_BUMP) == 0);
        }
        else
        {
            lighting = use_bump && input.lighting_kind == 2
                ? SampleAmbientCube(input.ambient_cube_offset, normal) : input.color;
        }

        [branch]
        if (g_shadow_light_count != 0 && input.lighting_kind == 2)
            lighting += EvaluateShadowedModelLighting(input.world_position, normal);

        bool phong = (material.flags & MATERIAL_PHONG) != 0;
        [branch]
        if (phong || (input.lighting_kind == 0 && g_dynamic_light_count != 0))
        {
            float3 to_eye = normalize(g_camera_origin - input.world_position);
            float3 reflection = reflect(-to_eye, normal);
            float exponent = max(material.phong_exponent, 1.0f);
            if (phong && material.phong_exponent_id != 0)
            {
                exponent = 1.0f + 149.0f * SampleMaterial(material.phong_exponent_id, material.base_transform, uv, uv_x, uv_y).r;
            }

            float3 specular;
            lighting += EvaluateDynamicLights(input.world_position, normal, reflection, input.lighting_kind, phong, exponent, specular);
            if (phong)
            {
                specular += EvaluateDirectionalPhong(input.world_position, normal, reflection, exponent);
                float mask = (material.flags & MATERIAL_PHONG_BASE_ALPHA) != 0 ? base.a : normal_alpha;
                if ((material.flags & MATERIAL_INVERT_PHONG_MASK) != 0)
                    mask = 1.0f - mask;
                float facing = 1.0f - saturate(dot(normal, to_eye));
                float fresnel = facing < 0.5f ? lerp(material.phong_fresnel.x, material.phong_fresnel.y, facing * 2.0f)
                    : lerp(material.phong_fresnel.y, material.phong_fresnel.z, facing * 2.0f - 1.0f);
                phong_color = specular * (mask * fresnel * material.phong_boost) * material.phong_tint;
            }
        }

        if ((material.flags & MATERIAL_SELFILLUM) != 0 || material.selfillum_mask_id != 0)
        {
            if (material.selfillum_mask_id != 0)
                selfillum = SampleMaterial(material.selfillum_mask_id, material.base_transform, uv, uv_x, uv_y).r;
            lighting = lerp(lighting, material.selfillum_tint, selfillum);
        }
    }

    float3 color = base.rgb * material.tint * input.modulation * lighting + phong_color;
    [branch]
    if (material.envmap_id != 0)
    {
        float3 to_eye = normalize(g_camera_origin - input.world_position);
        float3 direction = reflect(-to_eye, normal);
        if ((material.flags & MATERIAL_ENVMAP_PARALLAX) != 0)
            direction = CorrectReflectionParallax(direction, input.world_position, material);
        float3 reflected = SampleReflection(material.envmap_id, direction);
        float3 mask = 1.0f;
        if (material.envmap_mask_id != 0)
            mask = SampleMaterial(material.envmap_mask_id, material.envmap_mask_transform, uv, uv_x, uv_y).rgb;
        if ((material.flags & MATERIAL_ENVMAP_BASE_ALPHA) != 0)
            mask *= 1.0f - base.a;
        if ((material.flags & MATERIAL_ENVMAP_NORMAL_ALPHA) != 0)
            mask *= normal_alpha;
        reflected *= mask * material.envmap_tint;
        reflected = lerp(reflected, reflected * reflected, material.envmap_contrast);
        float grey = dot(reflected, float3(0.299f, 0.587f, 0.114f));
        reflected = lerp(grey, reflected, material.envmap_saturation);
        float fresnel = lerp(material.fresnel_reflection, 1.0f, pow(1.0f - saturate(dot(normal, to_eye)), 5.0f));
        color += reflected * fresnel;
    }
    if (material.detail_texture_id != 0)
    {
        if (material.detail_mode == 5)
            color += material.detail_factor * detail.rgb;
        else if (material.detail_mode == 6)
        {
            float factor = material.detail_factor;
            float multiplier = factor >= 0.5f ? rcp(factor) : 4.0f * factor;
            float offset = factor >= 0.5f ? 1.0f - multiplier : -0.5f * multiplier;
            color += saturate(multiplier * detail.rgb + offset);
        }
    }
    if (g_fog_mode != 0 && (material.flags & MATERIAL_NO_FOG) == 0)
    {
        float inv_range = rcp(max(g_fog_end - g_fog_start, 1e-5f));
        float fog = g_fog_mode == 2 ? saturate((g_fog_z - input.world_position.z - 2.0f) * inv_range)
            : min(g_fog_max_density, saturate((distance(g_camera_origin, input.world_position) - g_fog_start) * inv_range));
        color = lerp(color, material.blend == 2 ? 0.0f : SrgbToLinear(g_fog_color), fog);
    }
    return float4(LinearToSrgb(color), base.a * material.opacity);
}
