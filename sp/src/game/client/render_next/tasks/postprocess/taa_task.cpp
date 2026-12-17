#include "cbase.h"
#include "taa_task.h"
#include "../../core/render_task_context.h"
#include "../../backend/render_backend.h"
#include "../../core/render_settings.h"

namespace
{
float ComputeHalton(uint32_t index, uint32_t base)
{
    float result = 0.0f;
    float fraction = 1.0f;
    while (index > 0)
    {
        fraction /= static_cast<float>(base);
        result += fraction * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}
}

void TaaTask::Initialize(gpu::DevicePtr const& device)
{
    device_ = device.get();
    pipeline_ = device->CreateComputePipeline("taa_resolve.cs");

    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    history_sampler_ = device->GetSampler(sampler_desc);

    descriptor_set_ = pipeline_->CreateDescriptorSet();
}

void TaaTask::ResetHistory(RenderBackendContext& backend)
{
    backend.image_layouts.erase(history_texture_.get());
    history_texture_.reset();
    has_valid_history_ = false;
}

void TaaTask::EnsureHistoryTexture(RenderTaskContext& context)
{
    uint32_t width = context.backend_resources.scene_color_texture->GetWidth();
    uint32_t height = context.backend_resources.scene_color_texture->GetHeight();
    gpu::ImageFormat const format = context.hdr ? gpu::ImageFormat::kRGBA16_Float : gpu::ImageFormat::kBGRA8_UNorm;
    if (history_texture_
        && history_texture_->GetWidth() == width
        && history_texture_->GetHeight() == height
        && history_texture_->GetFormat() == format)
    {
        return;
    }

    context.backend.image_layouts.erase(history_texture_.get());
    history_texture_ = device_->CreateImage(width, height, format, context.hdr
        ? gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kStorage
        : gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kStorage | gpu::ImageFlags::kSrgbViews);
    has_valid_history_ = false;
}

char const* TaaTask::GetName() const
{
    return "TaskTAA";
}

void TaaTask::Execute(RenderTaskContext& context)
{
    // A secondary view only copies its color to the output and keeps the main view's history.
    bool const history = !context.secondary_view;
    if (history)
        EnsureHistoryTexture(context);
    bool const valid_history = history && has_valid_history_;
    gpu::ImagePtr const& history_input = valid_history
        ? history_texture_
        : context.backend_resources.scene_color_texture;
    // HDR: resolve linear color for the post-processing pass. LDR: resolve straight into the shared target.
    gpu::ImagePtr const& output = context.hdr
        ? context.backend_resources.hdr_color_texture
        : context.backend_resources.color_texture;

    TransitionRenderImage(context.backend, context.backend_resources.scene_color_texture, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, context.backend_resources.velocity_texture, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, context.backend_resources.depth_texture, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, history_input, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, output, gpu::ImageLayout::kShaderReadWrite);

    descriptor_set_->Clear();
    // Filter premultiplied history in linear light. A disabled resolve is a byte-for-byte copy.
    gpu::ImageView color_view;
    color_view.srgb = !context.hdr && context.taa_enabled && valid_history;
    descriptor_set_->BindImage(*context.backend_resources.scene_color_texture, color_view, 0);
    descriptor_set_->BindImage(*context.backend_resources.velocity_texture, 1);
    descriptor_set_->BindImage(*context.backend_resources.depth_texture, 2);
    descriptor_set_->BindImage(*history_input, color_view, 3);
    descriptor_set_->BindImage(*output, 4);
    descriptor_set_->BindSampler(*history_sampler_, 5);

    context.backend.cmd_buffer->BindPipeline(pipeline_);
    context.backend.cmd_buffer->BindDescriptorSet(descriptor_set_);
    struct TaaConstants
    {
        VMatrix clip_reprojection;
        uint32_t taa_enabled;
        uint32_t has_history;
        uint32_t hdr;
        uint32_t history_filter;
    } constants = {};
    if (context.clip_reprojection)
        constants.clip_reprojection = *context.clip_reprojection;
    else
        constants.clip_reprojection.Identity();
    constants.taa_enabled = context.taa_enabled ? 1u : 0u;
    constants.has_history = valid_history ? 1u : 0u;
    constants.hdr = context.hdr ? 1u : 0u;
    constants.history_filter = context.settings.taa.history_filter;
    context.backend.cmd_buffer->SetRootConstants(&constants, sizeof(constants));
    context.backend.cmd_buffer->Dispatch((context.viewport_width + 15) / 16, (context.viewport_height + 15) / 16, 1);
    context.backend.cmd_buffer->StorageBarrier(output);
    if (!history)
        return;

    TransitionRenderImage(context.backend, output, gpu::ImageLayout::kCopySrc);
    TransitionRenderImage(context.backend, history_texture_, gpu::ImageLayout::kCopyDst);
    context.backend.cmd_buffer->CopyImage(history_texture_, output);
    TransitionRenderImage(context.backend, history_texture_, gpu::ImageLayout::kShaderRead);
    has_valid_history_ = context.taa_enabled;
}

Vector2D TaaTask::NextJitter(uint32_t width, uint32_t height)
{
    uint32_t const sample_index = jitter_index_++ % 8u + 1u;
    return Vector2D((ComputeHalton(sample_index, 2) - 0.5f) * 2.0f / static_cast<float>(width > 0 ? width : 1u),
        (ComputeHalton(sample_index, 3) - 0.5f) * -2.0f / static_cast<float>(height > 0 ? height : 1u));
}
