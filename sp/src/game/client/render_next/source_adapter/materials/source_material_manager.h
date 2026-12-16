#pragma once

#include "source_texture_manager.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>

struct RenderScene;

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
        kGrate = 524288 // Alpha-tested chain link or metal grating.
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
};
static_assert(sizeof(Material) == 444, "Material must match HLSL MaterialData");

class SourceMaterialManager
{
public:
    void Reset();
    void UpdateAnimatedTextures(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
        SourceTextureManager& textures);

    uint32_t LoadMaterial(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
        SourceTextureManager& texture_manager, char const* material_name);

private:
    void EnsureFallbackMaterial(RenderScene& scene);

private:
    struct AnimatedLayer
    {
        uint32_t material_id;
        std::string material_name;
        std::string texture_name;
        char const* frame_var;
        SourceTextureManager::Usage usage;
        uint32_t Material::*field;
        int frames;
        int frame;
    };
    std::vector<AnimatedLayer> animated_layers_;
    std::unordered_map<std::string, uint32_t> material_ids_by_name_;
};
