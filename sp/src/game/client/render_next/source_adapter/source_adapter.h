#pragma once

#include "materials/source_texture_manager.h"
#include "decals/source_decal_manager.h"
#include "detail/source_detail_props.h"
#include "lighting/source_light_adapter.h"
#include "models/source_model_manager.h"
#include "models/source_renderable_entity_adapter.h"
#include "source_scene_cache.h"

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

class CClientRenderablesList;
class SourceMaterialManager;
struct RenderScene;

class SourceAdapter final
{
public:
    char const* GetLevelName() const;
    char const* GetSkyName() const;
    void GetSkyboxFaces(std::array<SkyFaceSource, 6>& out_texture_names) const;
    // Loads the sv_skyname faces into the texture table and points the scene's sky faces at them.
    void LoadSkybox(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager) const;

    void BuildWorldScene(char const* level_name, RenderScene& out_scene, gpu::DevicePtr const& device,
        gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
        SourceTextureManager& texture_manager, SourceMaterialManager& material_manager);
    // view_models: also add the view models, as RenderInstance::kViewModel.
    void UpdateRenderableEntities(RenderScene& scene, CClientRenderablesList const* renderables, bool view_models,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

    void UnloadWorld();

    bool DrawsEntity(IClientRenderable const* renderable) const
    {
        // The prop cache already tracks membership in the current view.
        auto const it = build_cache_.props.find(renderable);
        if (it != build_cache_.props.end())
            return it->second.last_seen != 0;
        return renderable_entity_adapter_.DrawsEntity(renderable);
    }

    SourceRenderableEntityAdapter renderable_entity_adapter_;
    SourceLightAdapter light_adapter_;
    SourceModelManager model_manager_;
    SourceDecalManager decal_manager_;
    SourceDetailProps detail_props_;
    SourceSceneBuildCache build_cache_;
};
