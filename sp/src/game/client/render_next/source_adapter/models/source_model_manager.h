#pragma once

#include "../../core/render_types.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class SourceMaterialManager;
class SourceTextureManager;
struct RenderScene;
struct StaticPropInstance;

// Appends Source's model lighting at a point as a six-axis ambient cube; returns its offset.
uint32_t AppendAmbientCube(Vector const& world_position, bool ambient_boost, RenderScene& io_scene);

struct dworldlight_t;

// Six ambient cube faces (first w = local light count, second w = baked sun visibility),
// then four float4 per local light; returns its offset.
uint32_t AppendLightingBlock(Vector const (&cube)[6], dworldlight_t const* const* lights, Vector const* colors,
    int count, RenderScene& io_scene, bool sun_visible, bool tag_local_ids = true);

class SourceModelManager
{
public:
    void Reset();

    // True only when DX12 takes over color rendering.
    bool LoadModel(char const* model_name, int skin, int body, matrix3x4_t const& model_to_world, Vector const* lighting_origin, RenderScene& io_scene,
        uint32_t bone_offset, uint32_t bone_count,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager, float const* modulation = nullptr, StaticPropInstance const* prop = nullptr);

    // Load the geometry and textures of every studio model in the precache table,
    // as Source does at level load, so entities that spawn later do not hitch.
    void PreloadPrecachedModels(RenderScene& io_scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

private:
    struct ModelMeshRange
    {
        RenderInstance instance;
        int bodygroup_base;
        int bodygroup_count;
        int bodygroup_model;
        uint32_t checksum;
        uint32_t lod;
        std::vector<uint32_t> group_sizes;
        bool ambient_boost; // STUDIOHDR_FLAGS_AMBIENT_BOOST
        bool uses_bumpmapping; // STUDIOHDR_FLAGS_USES_BUMPMAPPING
    };

    static bool AppendInstanceRanges(std::vector<ModelMeshRange> const& cached_instances, int body,
        matrix3x4_t const& model_to_world, Vector const* lighting_origin, uint32_t bone_offset,
        uint32_t bone_count, RenderScene& io_scene, float const* modulation, StaticPropInstance const* prop);

    bool AppendLoadedModelGeometry(char const* model_name, int skin, RenderScene& io_scene,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager, std::vector<ModelMeshRange>& out_cached_instances);

private:
    std::unordered_map<std::string, uint32_t> material_indices_;
    std::unordered_map<std::string, std::vector<ModelMeshRange>> model_instances_by_key_;
};
