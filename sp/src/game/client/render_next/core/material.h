#pragma once

#include <cstdint>

struct Material
{
    enum Blend : uint32_t { kOpaque, kTranslucent, kAdditive };
    enum Flags : uint32_t
    {
        kUnlit = 1, kSelfIllum = 2, kWater = 4, kSsBump = 8, kNoDiffuseBump = 16, kNoFog = 32,
        kEnvBaseAlpha = 64, kEnvNormalAlpha = 128, kEnvParallax = 256, kPhong = 512,
        kPhongBaseAlpha = 1024, kInvertPhongMask = 2048, kLocalCubemap = 4096, kHalfLambert = 8192, kSrgbAlbedo = 16384, kLinearModulation = 32768,
        kDecalModulate = 65536,
        kNoCull = 131072, // $nocull: drawn without back-face culling.
        kOpaqueAlpha = 262144, // The shader writes alpha 1 (UnlitTwoTexture).
        kNoDebugOverride = 1048576,
        kGrate = 524288, // Alpha-tested chain link or metal grating.
        kEyes = 2097152, // Eyes shader: detail_texture_id is $iris, projected per eyeball.
        kBrushPhong = 4194304, // LightmappedGeneric $phong: a highlight from the flashlight only.
        kRimLight = 8388608, // Skin $rimlight.
        kPhongAlbedoTint = 16777216, // Skin $phongalbedotint: $phongexponenttexture's g tints by albedo.
        kSkinEnvmapMask = 33554432 // Mapbase skin: $envmapmask holds the phong mask.
    };

    uint32_t albedo_texture_id = 0;
    uint32_t alpha_test = 0;
    uint32_t blend = kOpaque;
    float alpha_test_reference = 0.0f; // Use the pass default when the material has no override.
    uint32_t flags = 0;
    float opacity = 1.0f;
    float tint[3] = {1.0f, 1.0f, 1.0f};
    uint32_t albedo2_texture_id = 0;
    uint32_t detail_texture_id = 0;
    uint32_t bump_texture_id = 0;
    uint32_t bump2_texture_id = 0;
    uint32_t blend_mask_id = 0;
    uint32_t selfillum_mask_id = 0;
    uint32_t detail_mode = 0;
    float detail_factor = 1.0f;
    float detail_tint[3] = {1.0f, 1.0f, 1.0f};
    float selfillum_tint[3] = {1.0f, 1.0f, 1.0f};
    float base_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    float base2_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    float detail_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    float bump_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    float bump2_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    float blend_mask_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    uint32_t envmap_id = 0;
    uint32_t envmap_mask_id = 0;
    float envmap_tint[3] = {1.0f, 1.0f, 1.0f};
    float envmap_contrast = 0.0f;
    float envmap_saturation = 1.0f;
    float fresnel_reflection = 1.0f;
    float envmap_mask_transform[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    float envmap_bounds[3][4] = {};
    float envmap_origin[3] = {};
    float phong_exponent = 5.0f;
    float phong_boost = 1.0f;
    float phong_tint[3] = {1.0f, 1.0f, 1.0f};
    float phong_fresnel[3] = {0.0f, 0.5f, 1.0f};
    uint32_t phong_exponent_id = 0;
    uint32_t light_warp_id = 0; // $lightwarptexture
    uint32_t phong_warp_id = 0; // $phongwarptexture
    float rim_exponent = 4.0f;
    float rim_boost = 1.0f;
    float rim_mask = 0.0f; // weight of $phongexponenttexture's alpha as the rim mask
    float envmap_fresnel = 0.0f; // skin $envmapfresnel

    // The Water shader (water.cpp). bump_texture_id and bump_transform hold $normalmap and
    // $bumptransform, envmap_id $envmap. Tints and the fog color stay in gamma space as authored.
    enum WaterFlags : uint32_t
    {
        kWaterRefract = 1,       // $refracttexture: the refraction pass samples it
        kWaterReflect = 2,       // $reflecttexture with $forceexpensive
        kWaterExpensive = 4,     // DrawReflectionRefraction
        kWaterCheap = 8,         // DrawCheapWater: the envmap pass
        kWaterCheapBlend = 16,   // DrawCheapWater blends (no $forcecheap)
        kWaterNoFresnel = 32,    // $nofresnel
        kWaterBlurRefract = 64,  // $blurrefract
        kWaterMultitexture = 128 // $scroll1: three normal map layers
    };
    float water_refract_tint[3] = {1.0f, 1.0f, 1.0f};
    float water_refract_amount = 0.0f;
    float water_reflect_tint[3] = {1.0f, 1.0f, 1.0f};
    float water_reflect_amount = 0.8f;
    float water_fog_color[3] = {};
    float water_fog_start = 0.0f;
    float water_fog_end = 0.0f;
    float water_reflect_blend = 1.0f; // $reflectblendfactor
    float water_cheap_start = 500.0f; // $cheapwaterstartdistance
    float water_cheap_end = 1000.0f;  // $cheapwaterenddistance
    float water_scroll[4] = {};       // $scroll1.xy, $scroll2.xy
    uint32_t water_flags = 0;
};
static_assert(sizeof(Material) == 552, "Material must match HLSL MaterialData");
