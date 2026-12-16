#pragma once

#include "model_types.h"
#include "../../core/render_scene.h"
#include "source_model_manager.h"
#include "../source_scene_cache.h"
#include <unordered_set>

class IClientRenderable;
class CClientRenderablesList;

class SourceRenderableEntityAdapter
{
public:
    bool DrawsEntity(IClientRenderable const* renderable) const { return drawn_entities_.count(renderable) != 0; }
    void UpdateRenderableEntities(RenderScene& scene, CClientRenderablesList const* renderables,
        SourceSceneBuildCache& build_cache, SourceModelManager& model_manager,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

private:
    std::unordered_set<IClientRenderable const*> drawn_entities_;
};
