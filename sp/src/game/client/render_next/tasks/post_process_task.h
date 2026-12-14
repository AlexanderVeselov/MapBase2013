#pragma once

#include "render_graph.h"

#include "gpu_descriptor_set.hpp"
#include "gpu_pipeline.hpp"

// r_rendernext_hdr: maps the resolved linear HDR color to the shared 8-bit sRGB target.
class PostProcessTask final : public RenderTask
{
public:
    void Initialize(gpu::DevicePtr const& device);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

private:
    gpu::ComputePipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
};
