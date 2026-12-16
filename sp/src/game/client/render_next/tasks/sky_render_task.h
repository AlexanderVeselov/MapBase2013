#pragma once

#include "../core/render_graph.h"
#include "../source_adapter/materials/source_texture_manager.h"

#include "../backend/gpu_scene_resources.h"

#include "gpu_descriptor_set.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"

class SkyRenderTask final : public RenderTask
{
public:
    void Initialize(gpu::DevicePtr const& device, RenderBackendResources const& backend_resources, RenderScene const& scene,
        SourceTextureManager const& texture_manager);
    void UpdateBindings(RenderBackendResources const& backend_resources, RenderScene const& scene, SourceTextureManager const& texture_manager);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

private:
    gpu::ComputePipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
    gpu::ComputePipelinePtr background_pipeline_;
    gpu::DescriptorSetPtr background_descriptor_set_;
    gpu::SamplerPtr sky_sampler_;
};

