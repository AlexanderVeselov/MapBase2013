#pragma once

#include "../../core/render_task.h"

#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"

#include <vector>

// r_rendernext_hdr: bloom (Jimenez 2014 downsample/upsample chain), tone mapping and dithering
// of the resolved linear HDR color into the shared 8-bit sRGB target.
class PostProcessTask final : public RenderTask
{
public:
    static constexpr uint32_t kMaxBloomMips = 6;

    void Initialize(gpu::DevicePtr const& device);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

private:
    void EnsureBloomChain(RenderTaskContext& context);
    void ExecuteBloom(RenderTaskContext& context);

private:
    gpu::Device* device_ = nullptr;
    gpu::ComputePipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
    gpu::ComputePipelinePtr downsample_pipeline_;
    gpu::ComputePipelinePtr upsample_pipeline_;
    gpu::SamplerPtr linear_clamp_;
    std::vector<gpu::ImagePtr> bloom_mips_;
    std::vector<gpu::DescriptorSetPtr> downsample_sets_;
    std::vector<gpu::DescriptorSetPtr> upsample_sets_;
    gpu::ImagePtr bloom_source_; // the HDR color the downsample sets were bound to
    uint32_t frame_index_ = 0;
};
