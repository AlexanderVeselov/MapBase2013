#pragma once

#include "../core/render_task.h"

#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"

class SourceTextureManager;
struct RenderScene;
struct RenderBackendResources;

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
