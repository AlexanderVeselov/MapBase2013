#pragma once

#include "../render_scene.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class SourceModelManager
{
public:
    void Reset();

    bool LoadModel(char const* model_name, int skin, int body, matrix3x4_t const& model_to_world, bool use_per_vertex_lighting, RenderScene& io_scene,
        uint32_t bone_offset, uint32_t bone_count,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager, float const* modulation = nullptr);

private:
    struct ModelMeshRange
    {
        RenderInstance instance;
        int bodygroup_base;
        int bodygroup_count;
        int bodygroup_model;
    };

    static bool AppendInstanceRanges(std::vector<ModelMeshRange> const& cached_instances, int body,
        matrix3x4_t const& model_to_world, bool use_per_vertex_lighting, uint32_t bone_offset,
        uint32_t bone_count, RenderScene& io_scene, float const* modulation);

    bool AppendLoadedModelGeometry(char const* model_name, int skin, RenderScene& io_scene,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager, std::vector<ModelMeshRange>& out_cached_instances);

private:
    std::unordered_map<std::string, uint32_t> material_indices_;
    std::unordered_map<std::string, std::vector<ModelMeshRange>> model_instances_by_key_;
};
