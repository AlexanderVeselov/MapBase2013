#pragma once

#include "../../core/render_task.h"

#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"
#include "mathlib/vector2d.h"

#include <cstdint>

struct RenderBackendContext;

class TaaTask final : public RenderTask
{
public:
    void Initialize(gpu::DevicePtr const& device);
    void ResetHistory(RenderBackendContext& backend);
    // The sub-pixel projection offset in NDC for the next main view: 8 Halton (2, 3) samples.
    Vector2D NextJitter(uint32_t width, uint32_t height);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

private:
    void EnsureHistoryTexture(RenderTaskContext& context);

private:
    gpu::Device* device_ = nullptr;
    gpu::ImagePtr history_texture_;
    bool has_valid_history_ = false;
    uint32_t jitter_index_ = 0;
    gpu::ComputePipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
    gpu::SamplerPtr history_sampler_;
};
