static const uint MATERIAL_NO_CULL = 131072u;
static const uint MATERIAL_NO_DEBUG_OVERRIDE = 1048576u;
static const uint MATERIAL_EYES = 2097152u; // detail_texture_id is $iris, at the iris projection
static const uint MATERIAL_BRUSH_PHONG = 4194304u; // LightmappedGeneric $phong: flashlight highlight only
static const uint MATERIAL_RIM_LIGHT = 8388608u;
static const uint MATERIAL_PHONG_ALBEDO_TINT = 16777216u;
static const uint MATERIAL_SKIN_ENVMAP_MASK = 33554432u;
static const uint MATERIAL_UNLIT = 1u;
static const uint MATERIAL_SELFILLUM = 2u;
static const uint MATERIAL_SSBUMP = 8u;
static const uint MATERIAL_NO_DIFFUSE_BUMP = 16u;
static const uint MATERIAL_NO_FOG = 32u;
static const uint MATERIAL_ENVMAP_BASE_ALPHA = 64u;
static const uint MATERIAL_ENVMAP_NORMAL_ALPHA = 128u;
static const uint MATERIAL_ENVMAP_PARALLAX = 256u;
static const uint MATERIAL_PHONG = 512u;
static const uint MATERIAL_PHONG_BASE_ALPHA = 1024u;
static const uint MATERIAL_INVERT_PHONG_MASK = 2048u;
static const uint MATERIAL_HALF_LAMBERT = 8192u;
static const uint MATERIAL_SRGB_ALBEDO = 16384u;
static const uint MATERIAL_DECAL_MODULATE = 65536u;
static const uint MATERIAL_OPAQUE_ALPHA = 262144u; // UnlitTwoTexture writes alpha 1
static const uint MATERIAL_LINEAR_MODULATION = 32768u; // VertexLitGeneric: per-instance color is gamma -> linear

struct MaterialData
{
    uint albedo_texture_id;
    uint alpha_test;
    uint blend;
    float alpha_test_reference;
    uint flags;
    float opacity;
    float3 tint;
    uint albedo2_texture_id;
    uint detail_texture_id;
    uint bump_texture_id;
    uint bump2_texture_id;
    uint blend_mask_id;
    uint selfillum_mask_id;
    uint detail_mode;
    float detail_factor;
    float3 detail_tint;
    float3 selfillum_tint;
    float4 base_transform[2];
    float4 base2_transform[2];
    float4 detail_transform[2];
    float4 bump_transform[2];
    float4 bump2_transform[2];
    float4 blend_mask_transform[2];
    uint envmap_id;
    uint envmap_mask_id;
    float3 envmap_tint;
    float envmap_contrast;
    float envmap_saturation;
    float fresnel_reflection;
    float4 envmap_mask_transform[2];
    float4 envmap_bounds[3];
    float3 envmap_origin;
    float phong_exponent;
    float phong_boost;
    float3 phong_tint;
    float3 phong_fresnel;
    uint phong_exponent_id;
    uint light_warp_id;
    uint phong_warp_id;
    float rim_exponent;
    float rim_boost;
    float rim_mask;
    float envmap_fresnel;
    // The Water shader (Material::WaterFlags).
    float3 water_refract_tint;
    float water_refract_amount;
    float3 water_reflect_tint;
    float water_reflect_amount;
    float3 water_fog_color;
    float water_fog_start;
    float water_fog_end;
    float water_reflect_blend;
    float water_cheap_start;
    float water_cheap_end;
    float4 water_scroll;
    uint water_flags;
};
static const uint WATER_REFRACT = 1u;
static const uint WATER_REFLECT = 2u;
static const uint WATER_CHEAP_BLEND = 16u;
static const uint WATER_NO_FRESNEL = 32u;
static const uint WATER_BLUR_REFRACT = 64u;
static const uint WATER_MULTITEXTURE = 128u;

float2 TransformMaterialUV(float2 uv, float4 rows[2])
{
    return float2(dot(rows[0].xy, uv) + rows[0].w, dot(rows[1].xy, uv) + rows[1].w);
}
