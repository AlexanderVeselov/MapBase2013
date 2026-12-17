#include "cbase.h"
#include "sky_render_task.h"
#include "../core/render_task_context.h"
#include "../backend/render_backend.h"
#include "../core/texture_table.h"
#include "../core/render_scene.h"

namespace
{
constexpr uint32_t kMaxMaterialTextures = TextureTable::kTextureLimit;
}

void SkyRenderTask::Initialize(gpu::DevicePtr const& device, RenderBackendResources const& backend_resources,
    RenderScene const& scene, TextureTable const& texture_table)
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
    UpdateBindings(backend_resources, scene, texture_table);
}

void SkyRenderTask::UpdateBindings(RenderBackendResources const& backend_resources, RenderScene const& scene,
    TextureTable const& texture_table)
{
    std::vector<gpu::ImageDescriptor> image_descriptors(kMaxMaterialTextures);
    texture_table.BuildDescriptorArray(kMaxMaterialTextures, image_descriptors);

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
    if (context.clear_to_fog)
    {
        // The 8-bit scene target stores sRGB, as Source's clear writes it. The HDR one stores linear,
        // exposed color, as the surfaces' fog (SrgbToLinear(fog color) * the view's tone scale).
        float color[3];
        for (int i = 0; i < 3; ++i)
        {
            float const c = context.fog_color[i];
            color[i] = !context.hdr ? c
                : (c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f)) * context.scene.sky_exposure;
        }
        TransitionRenderImage(context.backend, context.backend_resources.scene_color_texture, gpu::ImageLayout::kRenderTarget);
        context.backend.cmd_buffer->ClearImage(context.backend_resources.scene_color_texture, color[0], color[1], color[2], 1.0f);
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
