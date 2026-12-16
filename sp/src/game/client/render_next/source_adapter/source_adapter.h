#pragma once

#include "engine_adapter.h"
#include "decals/source_decal_manager.h"
#include "lighting/source_light_adapter.h"
#include "models/source_model_manager.h"
#include "models/source_renderable_entity_adapter.h"
#include "source_scene_cache.h"

#include <array>
#include <string>
#include <vector>

class SourceAdapter final : public EngineAdapter
{
public:
    char const* GetLevelName() const override;
    char const* GetSkyName() const override;
    void GetSkyboxFaces(std::array<SkyFaceSource, 6>& out_texture_names) const override;

    void BuildWorldScene(char const* level_name, RenderScene& out_scene, gpu::DevicePtr const& device,
        gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
        SourceTextureManager& texture_manager, SourceMaterialManager& material_manager) override;
    void UpdateRenderableEntities(RenderScene& scene, CClientRenderablesList const* renderables,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager) override;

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
    SourceSceneBuildCache build_cache_;
};
