#include "cbase.h"
#include "sky_render_task.h"
#include "../core/render_task_context.h"
#include "../backend/render_backend.h"
#include "../source_adapter/materials/source_texture_manager.h"
#include "../core/render_scene.h"

namespace
{
constexpr uint32_t kMaxMaterialTextures = SourceTextureManager::kTextureLimit;
}

void SkyRenderTask::Initialize(gpu::DevicePtr const& device, RenderBackendResources const& backend_resources,
    RenderScene const& scene, SourceTextureManager const& texture_manager)
{
    pipeline_ = device->CreateComputePipeline("render_sky.cs");
    background_pipeline_ = device->CreateComputePipeline("copy_background.cs");
    background_descriptor_set_ = background_pipeline_->CreateDescriptorSet();

    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    sampler_desc.max_anisotropy = 8;
    sky_sampler_ = device->GetSampler(sampler_desc);

    descriptor_set_ = pipeline_->CreateDescriptorSet();
    UpdateBindings(backend_resources, scene, texture_manager);
}

void SkyRenderTask::UpdateBindings(RenderBackendResources const& backend_resources, RenderScene const& scene,
    SourceTextureManager const& texture_manager)
{
    std::vector<gpu::ImageDescriptor> image_descriptors(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, image_descriptors);

    descriptor_set_->Clear();
    descriptor_set_->BindBuffer(*backend_resources.inverse_view_proj_buffer, 0);
    descriptor_set_->BindImageArray(image_descriptors, 0, 1);
    descriptor_set_->BindSampler(*sky_sampler_, 0, 2);
}

char const* SkyRenderTask::GetName() const
{
    return "RenderSky";
}

void SkyRenderTask::Execute(RenderTaskContext& context)
{
    if (context.preserve_background && context.hdr && !context.debug_view && context.backend_resources.background_texture)
    {
        // The native 3D skybox Source drew before RenderNext, decoded into the linear scene color.
        TransitionRenderImage(context.backend, context.backend_resources.background_texture, gpu::ImageLayout::kShaderRead);
        TransitionRenderImage(context.backend, context.backend_resources.scene_color_texture, gpu::ImageLayout::kShaderReadWrite);
        background_descriptor_set_->BindImage(*context.backend_resources.background_texture, 0);
        background_descriptor_set_->BindImage(*context.backend_resources.scene_color_texture, 1);
        context.backend.cmd_buffer->BindPipeline(background_pipeline_);
        context.backend.cmd_buffer->BindDescriptorSet(background_descriptor_set_);
        context.backend.cmd_buffer->Dispatch((context.viewport_width + 15) / 16, (context.viewport_height + 15) / 16, 1);
        context.backend.cmd_buffer->StorageBarrier(context.backend_resources.scene_color_texture);
        return;
    }
    if (context.preserve_background || context.debug_view)
    {
        TransitionRenderImage(context.backend, context.backend_resources.scene_color_texture, gpu::ImageLayout::kRenderTarget);
        context.backend.cmd_buffer->ClearImage(context.backend_resources.scene_color_texture, 0.0f, 0.0f, 0.0f, context.debug_view ? 1.0f : 0.0f);
        return;
    }

    TransitionRenderImage(context.backend, context.backend_resources.scene_color_texture, gpu::ImageLayout::kShaderReadWrite);
    descriptor_set_->BindImage(*context.backend_resources.scene_color_texture, 6);
    context.backend.cmd_buffer->BindPipeline(pipeline_);
    context.backend.cmd_buffer->BindDescriptorSet(descriptor_set_);
    struct SkyConstants
    {
        decltype(context.scene.sky_faces) faces;
        uint32_t hdr;
    } constants = {context.scene.sky_faces, context.hdr ? 1u : 0u};
    for (auto& face : constants.faces)
        face.exposure = context.scene.sky_exposure;
    context.backend.cmd_buffer->SetRootConstants(&constants, sizeof(constants));
    context.backend.cmd_buffer->Dispatch((context.viewport_width + 15) / 16, (context.viewport_height + 15) / 16, 1);
    context.backend.cmd_buffer->StorageBarrier(context.backend_resources.scene_color_texture);
}
