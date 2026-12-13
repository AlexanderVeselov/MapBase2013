#pragma once

#include "../bsp_loader.h"
#include "../render_scene.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

class SourceTextureManager;
class SourceMaterialManager;

// World decals for RenderNext. The engine keeps its decals internally and draws them as part of
// the world it no longer renders, so RenderNext rebuilds them: infodecals from the entity lump at
// load, and runtime decals from the client's IVEfx::DecalShoot calls (impacts, blood, scorch).
class SourceDecalManager
{
public:
    // Takes the world surfaces, builds the static infodecals into the scene and reserves the
    // pool used by runtime decals. Call right after LoadBsp, before the static instances are cached.
    void BuildWorld(BspDecalData&& decal_data, RenderScene& scene, gpu::DevicePtr const& device,
        gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
        SourceTextureManager& texture_manager, SourceMaterialManager& material_manager);

    // Builds decals shot since the last frame and appends the instances of all live decals.
    void Update(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

private:
    struct Piece
    {
        uint32_t first_index = 0;
        uint32_t index_count = 0;
        uint32_t lightmap_index = 0;
    };

    struct Decal
    {
        uint32_t first_vertex = 0;
        uint32_t vertex_count = 0;
        uint32_t first_index = 0;
        uint32_t index_count = 0;
        uint32_t material_index = 0;
        float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        std::vector<Piece> pieces;
        // Placement on the surface nearest to the impact, for the engine's overlap limit.
        Vector position;
        Vector normal;
        Vector basis_s;
        Vector basis_t;
        float width = 0.0f;
        float height = 0.0f;
    };

    struct DecalMaterial
    {
        uint32_t material_index = 0;
        float width = 0.0f;
        float height = 0.0f;
        // Subrect decals live in a page (atlas) material.
        float uv_offset[2] = {0.0f, 0.0f};
        float uv_scale[2] = {1.0f, 1.0f};
    };

    bool ResolveMaterial(char const* material_name, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
        SourceTextureManager& texture_manager, SourceMaterialManager& material_manager, DecalMaterial& out_material);
    void BuildGeometry(RenderScene const& scene, Vector const& position, Vector const* s_axis, DecalMaterial const& material,
        std::vector<Vertex>& out_vertices, std::vector<uint32_t>& out_indices, std::vector<Piece>& out_pieces,
        Vector* out_normal = nullptr) const;
    void RemoveOverlappedDecal(Decal const& decal);
    bool Allocate(uint32_t vertex_count, uint32_t index_count, uint32_t& out_vertex, uint32_t& out_index);

    std::vector<DecalSurface> surfaces_;
    std::unordered_map<std::string, DecalMaterial> materials_;
    std::deque<Decal> decals_;
    uint32_t pool_first_vertex_ = 0;
    uint32_t pool_first_index_ = 0;
    uint32_t pool_vertex_cursor_ = 0;
    uint32_t pool_index_cursor_ = 0;
    bool pool_ready_ = false;
};
