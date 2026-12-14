#include "cbase.h"
#include "render_shadowmaps_task.h"

#include "../render_backend.h"
#include "mathlib/vmatrix.h"

#include <cmath>
#include <cstring>

namespace
{
constexpr uint32_t kMaxMaterialTextures = SourceTextureManager::kTextureLimit;

bool OutsideCascade(RenderScene::CasterBounds const& bounds, ShadowMatrix const& cascade)
{
    // Test only the two light-space side axes. Off-camera and tall casters
    // still contribute if their projection crosses the receiver slice.
    for (int i = 0; i < 2; ++i)
    {
        auto& m = cascade.m;
        Vector axis(m[0][i],m[1][i],m[2][i]);
        Vector absolute(fabsf(axis.x),fabsf(axis.y),fabsf(axis.z));
        float distance = fabsf(DotProduct(bounds.center,axis)+m[3][i]);
        if (distance > 1.f + DotProduct(bounds.extent,absolute))
            return true;
    }
    return false;
}

// Fixed light basis and depth interval. Translating the view can only move
// the XY projection by integral shadow texels, even with temporal jitter.
void UpdateCascades(RenderTaskContext& context)
{
    auto& scene = context.scene;
    auto const& light = scene.lights[0];
    Vector dir(light.direction[0],light.direction[1],light.direction[2]);
    VectorNormalize(dir);
    Vector axis = fabsf(dir.z) < .95f ? Vector(0,0,1) : Vector(0,1,0);
    Vector right, up;
    CrossProduct(dir, axis, right);
    VectorNormalize(right);
    CrossProduct(right, dir, up);
    float const z = 1.f / sun_csm::depth_span;
    for (int i = 0; i < sun_csm::count; ++i)
    {
        auto slice = sun_csm::Fit(i, context.tan_half_fov.x, context.tan_half_fov.y);
        Vector center = context.camera_origin + context.camera_forward * slice.center;
        float x = slice.Snap(DotProduct(right, center));
        float y = slice.Snap(DotProduct(up, center));
        float inv = 1.f / slice.radius;
        VMatrix matrix;
        matrix.Init(
            right.x*inv, right.y*inv, right.z*inv, -x*inv,
            up.x*inv, up.y*inv, up.z*inv, -y*inv,
            dir.x*z, dir.y*z, dir.z*z, .5f,
            0, 0, 0, 1);
        VMatrix gpu_matrix;
        MatrixTranspose(matrix, gpu_matrix);
        auto& dst = scene.shadow_matrices.Data()[i];
        std::memcpy(dst.m, gpu_matrix.Base(), sizeof(dst.m));
        dst.split = slice.end;
        dst.fade_start = slice.fade;
        dst.texel_size = slice.Texel();
        dst.inv_resolution = 1.f / sun_csm::resolution;
    }
    scene.shadow_matrices.MarkDirtyRange(0, sun_csm::count);
    scene.shadow_matrices.Sync(context.backend.device, *context.backend.cmd_buffer);
}
}

void RenderShadowmapsTask::Initialize(gpu::DevicePtr const& device, RenderScene const& scene,
    SourceTextureManager const& texture_manager)
{
    gpu::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.vs_filename = "render_shadowmap.vs";
    pipeline_desc.ps_filename = "render_shadowmap.ps";
    pipeline_desc.cull_mode = gpu::CullMode::kNone;
    pipeline_desc.depth_enabled = true;
    pipeline_desc.depth_write_enabled = true;
    pipeline_desc.depth_attachment_format = gpu::ImageFormat::kR32_Typeless;
    pipeline_ = device->CreateGraphicsPipeline(pipeline_desc);


    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.address_v = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.max_anisotropy = 8;
    texture_sampler_ = device->GetSampler(sampler_desc);

    descriptor_set_ = pipeline_->CreateDescriptorSet();
    UpdateSceneBindings(scene, texture_manager);
}

void RenderShadowmapsTask::UpdateSceneBindings(RenderScene const& scene, SourceTextureManager const& texture_manager)
{
    std::vector<gpu::ImageDescriptor> image_descriptors(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, image_descriptors);

    descriptor_set_->Clear();
    descriptor_set_->BindBuffer(*scene.shadow_matrices.GpuBuffer(), 9);
    descriptor_set_->BindBuffer(*scene.transforms.GpuBuffer(), 1);
    descriptor_set_->BindBuffer(*scene.instances.GpuBuffer(), 2);
    descriptor_set_->BindBuffer(*scene.bones.GpuBuffer(), 4);
    descriptor_set_->BindBuffer(*scene.materials.GpuBuffer(), 8);
    descriptor_set_->BindImageArray(image_descriptors, 0, 1);
    descriptor_set_->BindSampler(*texture_sampler_, 0, 2);
    texture_manager.BindMaterialSamplers(*descriptor_set_);
}

char const* RenderShadowmapsTask::GetName() const
{
    return "RenderShadowmaps";
}

void RenderShadowmapsTask::Execute(RenderTaskContext& context)
{
    if (!context.shadowmaps_enabled || context.rt_sun_shadows)
    {
        return;
    }

    gpu::BufferPtr const& vertex_buffer = context.scene.vertices.GpuBuffer();
    gpu::BufferPtr const& index_buffer = context.scene.indices.GpuBuffer();
    if (!vertex_buffer || !index_buffer || context.scene.instances.Size() == 0 || context.scene.shadowmap_textures.empty())
    {
        return;
    }

    UpdateCascades(context);
    context.backend.cmd_buffer->BindPipeline(pipeline_);
    context.backend.cmd_buffer->BindDescriptorSet(descriptor_set_);
    context.backend.cmd_buffer->SetVertexBuffer(vertex_buffer, sizeof(Vertex));
    context.backend.cmd_buffer->SetIndexBuffer(index_buffer);

    for (uint32_t cascade = 0; cascade < RenderScene::kMaxShadowmaps; ++cascade)
    {
        gpu::ImagePtr const& shadowmap = context.scene.shadowmap_textures[cascade];
        TransitionRenderImage(context.backend, shadowmap, gpu::ImageLayout::kRenderTarget);
        context.backend.cmd_buffer->SetViewport(gpu::Viewport{0.0f, 0.0f,
            static_cast<float>(RenderScene::kShadowmapResolution), static_cast<float>(RenderScene::kShadowmapResolution),
            0.0f, 1.0f});
        context.backend.cmd_buffer->SetScissor(gpu::Rect{0, 0,
            static_cast<int32_t>(RenderScene::kShadowmapResolution), static_cast<int32_t>(RenderScene::kShadowmapResolution)});
        context.backend.cmd_buffer->SetRenderTargets({}, shadowmap);
        context.backend.cmd_buffer->ClearDepthImage(shadowmap, 1.0f);

        for (uint32_t instance_index = 0; instance_index < context.scene.instances.Size(); ++instance_index)
        {
            RenderInstance const& instance = context.scene.instances[instance_index];
            if (instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
                || instance.is_visible == RenderInstance::kColorOnly || instance.is_visible == RenderInstance::kDecal)
            {
                continue;
            }
            if (instance.material_index < context.scene.materials.Size()
                && context.scene.materials[instance.material_index].blend != Material::kOpaque)
            {
                continue;
            }

            auto const& bounds = context.scene.static_casters;
            if (instance_index < bounds.size() && bounds[instance_index].extent.LengthSqr() > 0
                && OutsideCascade(bounds[instance_index], context.scene.shadow_matrices[cascade]))
                continue;
            uint32_t constants[] = {instance_index, cascade};
            context.backend.cmd_buffer->SetRootConstants(constants, sizeof(constants));
            context.backend.cmd_buffer->DrawIndexed(instance.index_count, 1, instance.index_offset,
                static_cast<int32_t>(instance.vertex_offset), instance_index);
        }

        TransitionRenderImage(context.backend, shadowmap, gpu::ImageLayout::kShaderRead);
    }


    context.backend.cmd_buffer->SetViewport(gpu::Viewport{0.0f, 0.0f, static_cast<float>(context.viewport_width),
        static_cast<float>(context.viewport_height), 0.0f, 1.0f});
    context.backend.cmd_buffer->SetScissor(gpu::Rect{0, 0, static_cast<int32_t>(context.viewport_width),
        static_cast<int32_t>(context.viewport_height)});
}
