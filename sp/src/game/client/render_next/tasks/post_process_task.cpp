#include "cbase.h"
#include "post_process_task.h"

void PostProcessTask::Initialize(gpu::DevicePtr const& device)
{
    pipeline_ = device->CreateComputePipeline("post_process.cs");
    descriptor_set_ = pipeline_->CreateDescriptorSet();
}

char const* PostProcessTask::GetName() const
{
    return "PostProcess";
}

void PostProcessTask::Execute(RenderTaskContext& context)
{
    if (!context.hdr)
        return;

    gpu::ImagePtr const& input = context.backend_resources.hdr_color_texture;
    gpu::ImagePtr const& output = context.backend_resources.color_texture;
    TransitionRenderImage(context.backend, input, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, output, gpu::ImageLayout::kShaderReadWrite);

    descriptor_set_->Clear();
    descriptor_set_->BindImage(*input, 0);
    descriptor_set_->BindImage(*output, 1);
    context.backend.cmd_buffer->BindPipeline(pipeline_);
    context.backend.cmd_buffer->BindDescriptorSet(descriptor_set_);
    context.backend.cmd_buffer->Dispatch((context.viewport_width + 15) / 16, (context.viewport_height + 15) / 16, 1);
    context.backend.cmd_buffer->StorageBarrier(output);
}
