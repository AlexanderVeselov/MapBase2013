#pragma once

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include "tier1/utlvector.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>

class CClientRenderablesList;
class IClientRenderable;
class SourceMaterialManager;
class SourceModelManager;
class SourceTextureManager;
struct RenderScene;
struct SourceSceneBuildCache;

class SourceRenderableEntityAdapter
{
public:
    bool DrawsEntity(IClientRenderable const* renderable) const { return drawn_entities_.count(renderable) != 0; }
    // view_models: also add the view models CViewRender::DrawViewModels would draw as plain
    // models, as RenderInstance::kViewModel.
    void UpdateRenderableEntities(RenderScene& scene, CClientRenderablesList const* renderables, bool view_models,
        SourceSceneBuildCache& build_cache, SourceModelManager& model_manager,
        gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

private:
    std::unordered_set<IClientRenderable const*> drawn_entities_;
    // The leaf system's view models of this frame (a handful), and CollateViewModelRenderables' second list.
    CUtlVector<IClientRenderable*> view_models_;
    CUtlVector<IClientRenderable*> view_model_scratch_;
    std::vector<float> flex_weights_;
    std::vector<float> flex_delayed_weights_;
};
