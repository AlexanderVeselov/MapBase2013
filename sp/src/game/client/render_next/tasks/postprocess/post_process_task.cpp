#include "cbase.h"
#include "post_process_task.h"
#include "../../core/render_task_context.h"
#include "../../backend/render_backend.h"
#include "../../core/render_settings.h"

#include <algorithm>
#include <utility>

void PostProcessTask::Initialize(gpu::DevicePtr const& device)
{
    device_ = device.get();
    pipeline_ = device->CreateComputePipeline("post_process.cs");
    descriptor_set_ = pipeline_->CreateDescriptorSet();
    downsample_pipeline_ = device->CreateComputePipeline("bloom_downsample.cs");
    upsample_pipeline_ = device->CreateComputePipeline("bloom_upsample.cs");

    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    linear_clamp_ = device->GetSampler(sampler_desc);

    bloom_mips_.clear();
    downsample_sets_.clear();
    upsample_sets_.clear();
    bloom_source_.reset();
}

char const* PostProcessTask::GetName() const
{
    return "PostProcess";
}

void PostProcessTask::EnsureBloomChain(RenderTaskContext& context)
{
    gpu::ImagePtr const& source = context.backend_resources.hdr_color_texture;
    uint32_t const width = (std::max)(1u, source->GetWidth() / 2);
    uint32_t const height = (std::max)(1u, source->GetHeight() / 2);
    if (!bloom_mips_.empty() && bloom_source_ == source && bloom_mips_[0]->GetWidth() == width
        && bloom_mips_[0]->GetHeight() == height)
        return;

    for (auto const& mip : bloom_mips_)
        context.backend.image_layouts.erase(mip.get());
    bloom_mips_.clear();
    downsample_sets_.clear();
    upsample_sets_.clear();
    bloom_source_ = source;

    // Half resolution down to about 8 pixels on the short side.
    uint32_t mip_width = width;
    uint32_t mip_height = height;
    while (bloom_mips_.size() < kMaxBloomMips && (bloom_mips_.empty() || (std::min)(mip_width, mip_height) >= 8))
    {
        bloom_mips_.push_back(device_->CreateImage(mip_width, mip_height, gpu::ImageFormat::kRGBA16_Float,
            gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kStorage));
        mip_width = (std::max)(1u, mip_width / 2);
        mip_height = (std::max)(1u, mip_height / 2);
    }

    for (size_t i = 0; i < bloom_mips_.size(); ++i)
    {
        gpu::DescriptorSetPtr set = downsample_pipeline_->CreateDescriptorSet();
        set->BindImage(i == 0 ? *source : *bloom_mips_[i - 1], 0);
        set->BindImage(*bloom_mips_[i], 1);
        set->BindSampler(*linear_clamp_, 2);
        downsample_sets_.push_back(std::move(set));
    }
    for (size_t i = 0; i + 1 < bloom_mips_.size(); ++i)
    {
        gpu::DescriptorSetPtr set = upsample_pipeline_->CreateDescriptorSet();
        set->BindImage(*bloom_mips_[i + 1], 0);
        set->BindImage(*bloom_mips_[i], 1);
        set->BindSampler(*linear_clamp_, 2);
        upsample_sets_.push_back(std::move(set));
    }
}

void PostProcessTask::ExecuteBloom(RenderTaskContext& context)
{
    EnsureBloomChain(context);
    auto& commands = *context.backend.cmd_buffer;

    commands.BindPipeline(downsample_pipeline_);
    for (size_t i = 0; i < bloom_mips_.size(); ++i)
    {
        gpu::ImagePtr const& source = i == 0 ? context.backend_resources.hdr_color_texture : bloom_mips_[i - 1];
        TransitionRenderImage(context.backend, source, gpu::ImageLayout::kShaderRead);
        TransitionRenderImage(context.backend, bloom_mips_[i], gpu::ImageLayout::kShaderReadWrite);
        struct { float source_texel[2]; uint32_t karis_average; } constants = {
            {1.0f / source->GetWidth(), 1.0f / source->GetHeight()}, i == 0 ? 1u : 0u};
        commands.BindDescriptorSet(downsample_sets_[i]);
        commands.SetRootConstants(&constants, sizeof(constants));
        commands.Dispatch((bloom_mips_[i]->GetWidth() + 7) / 8, (bloom_mips_[i]->GetHeight() + 7) / 8, 1);
        commands.StorageBarrier(bloom_mips_[i]);
    }

    commands.BindPipeline(upsample_pipeline_);
    for (size_t n = bloom_mips_.size() - 1; n-- > 0;)
    {
        TransitionRenderImage(context.backend, bloom_mips_[n + 1], gpu::ImageLayout::kShaderRead);
        TransitionRenderImage(context.backend, bloom_mips_[n], gpu::ImageLayout::kShaderReadWrite);
        struct { float lower_texel[2]; float radius; } constants = {
            {1.0f / bloom_mips_[n + 1]->GetWidth(), 1.0f / bloom_mips_[n + 1]->GetHeight()},
            context.settings.post.bloom_radius};
        commands.BindDescriptorSet(upsample_sets_[n]);
        commands.SetRootConstants(&constants, sizeof(constants));
        commands.Dispatch((bloom_mips_[n]->GetWidth() + 7) / 8, (bloom_mips_[n]->GetHeight() + 7) / 8, 1);
        commands.StorageBarrier(bloom_mips_[n]);
    }
}

void PostProcessTask::Execute(RenderTaskContext& context)
{
    if (!context.hdr)
        return;

    RenderSettings::PostProcess const& settings = context.settings.post;
    float const bloom_intensity = context.bloom_amount * settings.bloom_intensity;
    bool const bloom = context.bloom_enabled && bloom_intensity > 0.0f;
    if (bloom)
        ExecuteBloom(context);

    gpu::ImagePtr const& input = context.backend_resources.hdr_color_texture;
    gpu::ImagePtr const& output = context.backend_resources.color_texture;
    TransitionRenderImage(context.backend, input, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, output, gpu::ImageLayout::kShaderReadWrite);
    if (bloom)
        TransitionRenderImage(context.backend, bloom_mips_[0], gpu::ImageLayout::kShaderRead);

    descriptor_set_->Clear();
    descriptor_set_->BindImage(*input, 0);
    descriptor_set_->BindImage(*output, 1);
    // Without bloom any texture fills the slot; the shader does not read it.
    descriptor_set_->BindImage(bloom ? *bloom_mips_[0] : *input, 2);
    descriptor_set_->BindSampler(*linear_clamp_, 3);
    struct
    {
        uint32_t tonemapper;
        float bloom_intensity;
        float bloom_scale;
        uint32_t frame_index;
        uint32_t agx_look;
        uint32_t dither;
        float filmic_white;
        float filmic_exposure_bias;
        float output_scale;
    } constants = {settings.tonemapper, bloom ? (std::min)(bloom_intensity, 1.0f) : 0.0f,
        bloom ? 1.0f / bloom_mips_.size() : 0.0f, frame_index_++, settings.agx_look,
        settings.dither ? 1u : 0u, settings.filmic_white, settings.filmic_exposure_bias, context.output_scale};
    context.backend.cmd_buffer->BindPipeline(pipeline_);
    context.backend.cmd_buffer->BindDescriptorSet(descriptor_set_);
    context.backend.cmd_buffer->SetRootConstants(&constants, sizeof(constants));
    context.backend.cmd_buffer->Dispatch((context.viewport_width + 15) / 16, (context.viewport_height + 15) / 16, 1);
    context.backend.cmd_buffer->StorageBarrier(output);
}
