#pragma once

#include "../../core/render_task.h"
#include "../../backend/instanced_draws.h"

#include "gpu_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"
#include "mathlib/vmatrix.h"

class TextureTable;
struct RenderScene;

class RenderShadowmapsTask final : public RenderTask
{
public:
    void Initialize(gpu::DevicePtr const& device, RenderScene const& scene, TextureTable const& texture_table);
    void UpdateSceneBindings(RenderScene const& scene, TextureTable const& texture_table);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

private:
    gpu::GraphicsPipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
    // Every shadow target's instanced draws and the id buffer bound to t16.
    InstancedDrawList draws_;
    gpu::Buffer const* bound_ids_ = nullptr;
    gpu::SamplerPtr texture_sampler_;
};
