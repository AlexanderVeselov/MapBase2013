#pragma once

#include "../bsp/bsp_types.h"
#include "../../core/render_types.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

class SourceTextureManager;
class SourceMaterialManager;
struct RenderScene;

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
    // Decal geometry cut from one world surface.
    struct Piece
    {
        uint32_t surface = 0;
        uint32_t first_index = 0;
        uint32_t index_count = 0;
    };

    // One engine decal_t: a decal on a single surface. Decals shot together share a pool range.
    struct Decal
    {
        uint32_t surface = 0;
        uint32_t first_vertex = 0;
        uint32_t first_index = 0;
        uint32_t index_count = 0;
        uint32_t pool_vertex = 0;
        uint32_t pool_vertex_count = 0;
        uint32_t pool_index = 0;
        uint32_t pool_index_count = 0;
        uint32_t material_index = 0;
        float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        Vector position;
        Vector s_axis;
        bool has_s_axis = false;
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
        std::vector<Vertex>& out_vertices, std::vector<uint32_t>& out_indices, std::vector<Piece>& out_pieces) const;
    void RemoveOverlappedDecal(uint32_t surface, Vector const& position, Vector const* s_axis, float width, float height);
    bool Allocate(uint32_t vertex_count, uint32_t index_count, uint32_t& out_vertex, uint32_t& out_index);

    void BuildStaticDecals(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

    std::vector<DecalSurface> surfaces_;
    // Infodecals wait for the first frame: like CDecal::StaticDecal they need the entities to
    // tell world placements from decals that land on an entity.
    std::vector<BspStaticDecal> pending_static_decals_;
    std::vector<RenderInstance> static_decal_instances_;
    std::vector<WorldPartition::Id> static_decal_worlds_;
    std::unordered_map<std::string, DecalMaterial> materials_;
    std::deque<Decal> decals_;
    uint32_t pool_first_vertex_ = 0;
    uint32_t pool_first_index_ = 0;
    uint32_t pool_vertex_cursor_ = 0;
    uint32_t pool_index_cursor_ = 0;
    bool pool_ready_ = false;
};
