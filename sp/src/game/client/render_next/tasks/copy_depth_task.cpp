#include "cbase.h"
#include "copy_depth_task.h"
#include "../core/render_task_context.h"
#include "../backend/render_backend.h"

void CopyDepthTask::Initialize(gpu::DevicePtr const& device)
{
    pipeline_ = device->CreateComputePipeline("copy_depth.cs");
    descriptor_set_ = pipeline_->CreateDescriptorSet();
}

char const* CopyDepthTask::GetName() const
{
    return "CopyDepth";
}

void CopyDepthTask::Execute(RenderTaskContext& context)
{
    TransitionRenderImage(context.backend, context.backend_resources.depth_texture, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, context.backend_resources.shared_depth_texture, gpu::ImageLayout::kShaderReadWrite);
    descriptor_set_->Clear();
    descriptor_set_->BindImage(*context.backend_resources.depth_texture, 0);
    descriptor_set_->BindImage(*context.backend_resources.shared_depth_texture, 1);
    context.backend.cmd_buffer->BindPipeline(pipeline_);
    context.backend.cmd_buffer->BindDescriptorSet(descriptor_set_);
    // The rasterizer offset is jitter_ndc * size / 2, with NDC y pointing up.
    float jitter_pixels[2] = {
        context.jitter_ndc.x * 0.5f * static_cast<float>(context.viewport_width),
        -context.jitter_ndc.y * 0.5f * static_cast<float>(context.viewport_height)};
    context.backend.cmd_buffer->SetRootConstants(jitter_pixels, sizeof(jitter_pixels));
    context.backend.cmd_buffer->Dispatch((context.viewport_width + 15) / 16, (context.viewport_height + 15) / 16, 1);
    context.backend.cmd_buffer->StorageBarrier(context.backend_resources.shared_depth_texture);
}
