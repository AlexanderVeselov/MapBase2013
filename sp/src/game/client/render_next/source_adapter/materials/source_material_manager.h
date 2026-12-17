#pragma once

#include "source_texture_manager.h"
#include "../../core/material.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct RenderScene;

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
    struct WaterMaterial
    {
        uint32_t material_id;
        std::string material_name;
    };
    std::vector<WaterMaterial> water_materials_;
    std::unordered_map<std::string, uint32_t> material_ids_by_name_;
};
