// TextureManager stores clamp U, clamp V and point sampling in handle bits 16..18.
SamplerState g_clamp_u : register(s3, space2);
SamplerState g_clamp_v : register(s4, space2);
SamplerState g_clamp_uv : register(s5, space2);
SamplerState g_point : register(s6, space2);
SamplerState g_point_u : register(s7, space2);
SamplerState g_point_v : register(s8, space2);
SamplerState g_point_uv : register(s9, space2);

#include "color_space.hlsli"

float4 SampleMaterial(uint texture_id, float4 rows[2], float2 uv, float2 uv_x, float2 uv_y)
{
    float2 coordinates = TransformMaterialUV(uv, rows);
    float2 dx = float2(dot(rows[0].xy, uv_x), dot(rows[1].xy, uv_x));
    float2 dy = float2(dot(rows[0].xy, uv_y), dot(rows[1].xy, uv_y));
    uint index = NonUniformResourceIndex(texture_id & 0xffffu);
    [branch] switch (texture_id >> 16)
    {
    default: return g_textures[index].SampleGrad(g_sampler, coordinates, dx, dy);
    case 1: return g_textures[index].SampleGrad(g_clamp_u, coordinates, dx, dy);
    case 2: return g_textures[index].SampleGrad(g_clamp_v, coordinates, dx, dy);
    case 3: return g_textures[index].SampleGrad(g_clamp_uv, coordinates, dx, dy);
    case 4: return g_textures[index].SampleGrad(g_point, coordinates, dx, dy);
    case 5: return g_textures[index].SampleGrad(g_point_u, coordinates, dx, dy);
    case 6: return g_textures[index].SampleGrad(g_point_v, coordinates, dx, dy);
    case 7: return g_textures[index].SampleGrad(g_point_uv, coordinates, dx, dy);
    }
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

// All raster and ray passes agree about opacity. The caller chooses the
// footprint (zero gradients deliberately select mip 0 for visibility rays).
float SampleLayers(MaterialData material, float2 uv, float2 uv_x, float2 uv_y, float vertex_blend,
    bool model, bool lighting_only, out float4 base, out float4 detail, out float blend_weight, out float base_alpha)
{
    base = SampleMaterial(material.albedo_texture_id, material.base_transform, uv, uv_x, uv_y);
    if ((material.flags & MATERIAL_SRGB_ALBEDO) == 0)
        base.rgb = SrgbToLinear(base.rgb);
    blend_weight = saturate(vertex_blend);
    [branch]
    if (material.albedo2_texture_id != 0)
    {
        if (material.blend_mask_id != 0)
        {
            float2 mask = SampleMaterial(material.blend_mask_id, material.blend_mask_transform, uv, uv_x, uv_y).rg;
            // FANCY_BLENDING: smoothstep(max(0, g - r), min(1, g + r), blend).
            float min_blend = saturate(mask.g - mask.r);
            float max_blend = max(saturate(mask.g + mask.r), min_blend + 1.0f / 255.0f);
            blend_weight = smoothstep(min_blend, max_blend, blend_weight);
        }
        float4 layer = SampleMaterial(material.albedo2_texture_id, material.base2_transform, uv, uv_x, uv_y);
        if ((material.flags & MATERIAL_SRGB_ALBEDO) == 0)
            layer.rgb = SrgbToLinear(layer.rgb);
        base = lerp(base, layer, blend_weight);
    }

    // mat_fullbright 2 binds TEXTURE_GREY (128, read as sRGB) and drops detail/specular.
    if (lighting_only)
        base.rgb = SrgbToLinear(128.0f / 255.0f);
    base_alpha = base.a;
    detail = 1.0f;
    [branch]
    if (material.detail_texture_id != 0 && !lighting_only && (material.flags & MATERIAL_EYES) == 0)
    {
        // The texture view already matches the dx9 sampler sRGB state for this shader and mode.
        detail = SampleMaterial(material.detail_texture_id, material.detail_transform, uv, uv_x, uv_y);
        detail.rgb *= material.detail_tint;
        base = ApplyDetail(base, detail, material.detail_mode, material.detail_factor);
    }

    // LightmappedGeneric takes opacity from the blended base layer before applying detail.
    float alpha = model ? base.a : base_alpha;
    if ((material.flags & (MATERIAL_ENVMAP_BASE_ALPHA | MATERIAL_SELFILLUM)) != 0)
        alpha = 1.0f;
    alpha *= material.opacity;
    if ((material.flags & MATERIAL_OPAQUE_ALPHA) != 0)
        alpha = 1.0f;
    return alpha;
}

float AlphaThreshold(MaterialData material)
{
    return material.alpha_test_reference > 0.0f ? material.alpha_test_reference : 0.5f;
}
