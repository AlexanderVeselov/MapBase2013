#include "cbase.h"
#include "draw_scene_task.h"

#include <algorithm>

namespace
{
constexpr uint32_t kMaxMaterialTextures = SourceTextureManager::kTextureLimit;
constexpr uint32_t kMaxShadowmaps = RenderScene::kMaxShadowmaps;
}

void DrawSceneTask::Initialize(gpu::DevicePtr const& device, gpu::BufferPtr const& camera_buffer,
    RenderScene const& scene, PassType pass_type)
{
    (void)camera_buffer;
    (void)scene;
    device_ = device.get();
    pass_type_ = pass_type;
    pipelines_[0] = {};
    pipelines_[1] = {};
    CreatePipelines(false);

    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.address_v = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.max_anisotropy = 8;
    texture_sampler_ = device->GetSampler(sampler_desc);

    gpu::SamplerDesc lightmap_sampler_desc;
    lightmap_sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    lightmap_sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    lightmap_sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    lightmap_sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    lightmap_sampler_ = device->GetSampler(lightmap_sampler_desc);

    gpu::SamplerDesc shadowmap_sampler_desc;
    shadowmap_sampler_desc.min_filter = gpu::SamplerFilter::kNearest;
    shadowmap_sampler_desc.mag_filter = gpu::SamplerFilter::kNearest;
    shadowmap_sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    shadowmap_sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    shadowmap_sampler_desc.address_w = gpu::SamplerAddressMode::kClampToEdge;
    shadowmap_sampler_desc.comparison_func = gpu::SamplerComparisonFunc::kLessEqual;
    shadowmap_sampler_ = device->GetSampler(shadowmap_sampler_desc);

    descriptor_set_ = pipelines_[0].pipeline->CreateDescriptorSet();
}

void DrawSceneTask::CreatePipelines(bool hdr)
{
    Pipelines& pipelines = pipelines_[hdr ? 1 : 0];
    gpu::ImageFormat const color_format = hdr ? gpu::ImageFormat::kRGBA16_Float : gpu::ImageFormat::kBGRA8_UNorm;

    gpu::GraphicsPipelineDesc pipeline_desc;
    pipeline_desc.vs_filename = "render_scene.vs";
    pipeline_desc.ps_filename = pass_type_ == PassType::kOpaque ? "render_scene.ps" : "render_translucent.ps";
    // Source culls back faces of blended surfaces too, unless the material is $nocull: the
    // translucent stair brushes of d1_canals_01 otherwise blend their undersides over the treads.
    pipeline_desc.cull_mode = gpu::CullMode::kBack;
    pipeline_desc.color_attachment_formats = {color_format, gpu::ImageFormat::kRG16_Float};
    pipeline_desc.depth_enabled = true;
    pipeline_desc.depth_write_enabled = pass_type_ == PassType::kOpaque;
    pipeline_desc.depth_attachment_format = gpu::ImageFormat::kR32_Typeless;
    if (pass_type_ == PassType::kTranslucent)
    {
        // Blended draws write linear color through the scene's sRGB view (the HDR target is linear).
        pipeline_desc.color_attachment_formats[0] = hdr ? color_format : gpu::ImageFormat::kBGRA8_SRGB;
        pipeline_desc.color_blend_attachments.resize(2);
        pipeline_desc.color_blend_attachments[0].blend_enabled = true;
        pipeline_desc.color_blend_attachments[0].src_color_blend_factor = gpu::BlendFactor::kSrcAlpha;
        pipeline_desc.color_blend_attachments[0].dst_color_blend_factor = gpu::BlendFactor::kOneMinusSrcAlpha;
        pipeline_desc.color_blend_attachments[0].src_alpha_blend_factor = gpu::BlendFactor::kOne;
        pipeline_desc.color_blend_attachments[0].dst_alpha_blend_factor = gpu::BlendFactor::kOneMinusSrcAlpha;
        pipeline_desc.color_blend_attachments[1].color_write_mask = gpu::kColorWriteNone;
    }
    pipelines.pipeline = device_->CreateGraphicsPipeline(pipeline_desc);
    gpu::GraphicsPipelineDesc nocull_desc = pipeline_desc;
    nocull_desc.cull_mode = gpu::CullMode::kNone;
    pipelines.nocull = device_->CreateGraphicsPipeline(nocull_desc);
    if (pass_type_ == PassType::kTranslucent)
    {
        pipeline_desc.color_blend_attachments[0].dst_color_blend_factor = gpu::BlendFactor::kOne;
        pipeline_desc.color_blend_attachments[0].color_write_mask = gpu::kColorWriteR | gpu::kColorWriteG | gpu::kColorWriteB;
        pipelines.additive = device_->CreateGraphicsPipeline(pipeline_desc);
        nocull_desc = pipeline_desc;
        nocull_desc.cull_mode = gpu::CullMode::kNone;
        pipelines.additive_nocull = device_->CreateGraphicsPipeline(nocull_desc);

        // Overlays and decals: depth-tested against the surfaces they lie on, before translucents.
        gpu::GraphicsPipelineDesc decal_desc = pipeline_desc;
        decal_desc.ps_filename = "render_decal.ps";
        decal_desc.depth_func = gpu::DepthFunc::kLessEqual;
        // Decal fragments keep the winding of the faces they were cut from.
        decal_desc.cull_mode = gpu::CullMode::kBack;
        auto& decal_blend = decal_desc.color_blend_attachments[0];
        decal_blend.src_color_blend_factor = gpu::BlendFactor::kSrcAlpha;
        decal_blend.dst_color_blend_factor = gpu::BlendFactor::kOneMinusSrcAlpha;
        decal_blend.color_write_mask = gpu::kColorWriteR | gpu::kColorWriteG | gpu::kColorWriteB;
        pipelines.decal = device_->CreateGraphicsPipeline(decal_desc);
        decal_blend.dst_color_blend_factor = gpu::BlendFactor::kOne;
        pipelines.decal_additive = device_->CreateGraphicsPipeline(decal_desc);
        decal_blend.src_color_blend_factor = gpu::BlendFactor::kDstColor;
        decal_blend.dst_color_blend_factor = gpu::BlendFactor::kSrcColor;
        // DecalModulate disables sRGB writes and modulates the gamma-space framebuffer. On the
        // linear HDR target the shader converts the modulation to linear light instead.
        decal_desc.color_attachment_formats[0] = color_format;
        pipelines.decal_modulate = device_->CreateGraphicsPipeline(decal_desc);
    }
}

void DrawSceneTask::UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
    SourceTextureManager const& texture_manager)
{
    std::vector<gpu::ImageDescriptor> image_descriptors(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, image_descriptors);
    std::vector<gpu::ImageDescriptor> cubemap_descriptors(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, cubemap_descriptors, true);
    std::vector<gpu::ImageDescriptor> shadowmap_descriptors(kMaxShadowmaps);
    for (uint32_t shadowmap_index = 0; shadowmap_index < kMaxShadowmaps; ++shadowmap_index)
    {
        gpu::ImagePtr const& shadowmap_image = shadowmap_index < scene.shadowmap_textures.size()
            ? scene.shadowmap_textures[shadowmap_index]
            : scene.fallback_shadowmap_texture;
        if (!shadowmap_image)
        {
            continue;
        }

        shadowmap_descriptors[shadowmap_index].image = shadowmap_image.get();
    }

    descriptor_set_->Clear();
    descriptor_set_->BindBuffer(*camera_buffer, 0);
    descriptor_set_->BindBuffer(*scene.transforms.GpuBuffer(), 1);
    descriptor_set_->BindBuffer(*scene.instances.GpuBuffer(), 2);
    descriptor_set_->BindBuffer(*scene.static_colors.GpuBuffer(), 3);
    descriptor_set_->BindBuffer(*scene.bones.GpuBuffer(), 4);
    descriptor_set_->BindBuffer(*scene.ambient_cubes.GpuBuffer(), 5);
    descriptor_set_->BindBuffer(*scene.prev_transforms.GpuBuffer(), 6);
    descriptor_set_->BindBuffer(*scene.prev_bones.GpuBuffer(), 13);
    descriptor_set_->BindBuffer(*scene.lights.GpuBuffer(), 7);
    descriptor_set_->BindBuffer(*scene.materials.GpuBuffer(), 8);
    descriptor_set_->BindBuffer(*scene.shadow_matrices.GpuBuffer(), 9);
    descriptor_set_->BindBuffer(*scene.face_lightmaps.GpuBuffer(), 10);
    descriptor_set_->BindBuffer(*scene.light_styles, 11);
    descriptor_set_->BindBuffer(*scene.runtime_lights, 12);
    descriptor_set_->BindBuffer(*scene.light_grid, 14);
    descriptor_set_->BindBuffer(*scene.local_bindings.GpuBuffer(), 15);
    descriptor_set_->BindImage(*(scene.local_atlas ? scene.local_atlas : scene.fallback_shadowmap_texture), 4, 3);
    descriptor_set_->BindImage(*(scene.flashlight_depth ? scene.flashlight_depth : scene.fallback_shadowmap_texture), 6, 3);
    descriptor_set_->BindImageArray(image_descriptors, 0, 1);
    descriptor_set_->BindSampler(*texture_sampler_, 0, 2);
    texture_manager.BindMaterialSamplers(*descriptor_set_);
    descriptor_set_->BindSampler(*lightmap_sampler_, 1, 2);
    descriptor_set_->BindSampler(*shadowmap_sampler_, 2, 2);
    descriptor_set_->BindImage(*(scene.lightmap_texture ? scene.lightmap_texture : scene.fallback_lightmap_texture), 0, 3);
    descriptor_set_->BindImage(*(scene.bounce_texture ? scene.bounce_texture : scene.fallback_lightmap_texture), 5, 3);
    descriptor_set_->BindImage(*(scene.no_sun_texture ? scene.no_sun_texture : scene.fallback_lightmap_texture), 1, 3);
    descriptor_set_->BindImageArray(shadowmap_descriptors, 0, 4);
    descriptor_set_->BindImageArray(cubemap_descriptors, 0, 5);
    // Only the opaque pass reads the ray traced sun visibility; until it exists, bind any texture.
    bound_sun_visibility_ = nullptr;
    bound_reflection_ = nullptr;
    if (pass_type_ == PassType::kOpaque)
    {
        gpu::ImagePtr const& placeholder = scene.fallback_lightmap_texture;
        if (placeholder)
        {
            descriptor_set_->BindImage(*placeholder, 2, 3);
            descriptor_set_->BindImage(*placeholder, 3, 3);
            bound_sun_visibility_ = placeholder.get();
            bound_reflection_ = placeholder.get();
        }
    }
}

char const* DrawSceneTask::GetName() const
{
    return pass_type_ == PassType::kOpaque ? "DrawSceneOpaque" : "DrawSceneTranslucent";
}

void DrawSceneTask::Execute(RenderTaskContext& context)
{
    if (context.debug_view && pass_type_ == PassType::kTranslucent)
        return;
    Pipelines& pipelines = pipelines_[context.hdr ? 1 : 0];
    if (!pipelines.pipeline)
        CreatePipelines(context.hdr);
    if (pass_type_ == PassType::kOpaque && context.rt_sun_visibility
        && context.rt_sun_visibility.get() != bound_sun_visibility_)
    {
        descriptor_set_->BindImage(*context.rt_sun_visibility, 2, 3);
        bound_sun_visibility_ = context.rt_sun_visibility.get();
    }
    if (pass_type_ == PassType::kOpaque && context.rt_reflection && context.rt_reflection.get() != bound_reflection_)
    {
        descriptor_set_->BindImage(*context.rt_reflection, 3, 3);
        bound_reflection_ = context.rt_reflection.get();
    }
    if (pass_type_ == PassType::kOpaque)
    {
        TransitionRenderImage(context.backend, context.backend_resources.scene_color_texture, gpu::ImageLayout::kRenderTarget);
        TransitionRenderImage(context.backend, context.backend_resources.velocity_texture, gpu::ImageLayout::kRenderTarget);
        TransitionRenderImage(context.backend, context.backend_resources.depth_texture, gpu::ImageLayout::kRenderTarget);
        context.backend.cmd_buffer->ClearImage(context.backend_resources.velocity_texture, 0.0f, 0.0f, 0.0f, 0.0f);
    }

    auto set_render_targets = [&](bool srgb_color)
    {
        context.backend.cmd_buffer->SetRenderTargets(
            {context.backend_resources.scene_color_texture, context.backend_resources.velocity_texture},
            context.backend_resources.depth_texture, srgb_color && !context.hdr ? 1u : 0u);
    };
    bool srgb_color = pass_type_ == PassType::kTranslucent;
    set_render_targets(srgb_color);
    if (pass_type_ == PassType::kOpaque)
    {
        context.backend.cmd_buffer->ClearDepthImage(context.backend_resources.depth_texture, 1.0f);
    }

    gpu::BufferPtr const& vertex_buffer = context.scene.vertices.GpuBuffer();
    gpu::BufferPtr const& index_buffer = context.scene.indices.GpuBuffer();
    if (!vertex_buffer || !index_buffer || context.scene.instances.Size() == 0)
    {
        return;
    }

    auto& commands = *context.backend.cmd_buffer;
    commands.BindPipeline(pipelines.pipeline);
    commands.BindDescriptorSet(descriptor_set_);
    commands.SetVertexBuffer(vertex_buffer, sizeof(Vertex));
    commands.SetIndexBuffer(index_buffer);

    auto draw_instance = [&](uint32_t index)
    {
        RenderInstance const& instance = context.scene.instances[index];
        commands.SetRootConstants(&index, sizeof(index));
        commands.DrawIndexed(instance.index_count, 1, instance.index_offset,
            static_cast<int32_t>(instance.vertex_offset), index);
    };

    struct TransparentDraw { uint32_t index; float depth; };
    std::vector<TransparentDraw> transparent_draws;
    std::vector<uint32_t> decal_draws;
    bool nocull_bound = false;
    for (uint32_t instance_index = 0; instance_index < context.scene.instances.Size(); ++instance_index)
    {
        RenderInstance const& instance = context.scene.instances[instance_index];
        if (instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
            || instance.is_visible == RenderInstance::kShadowOnly)
        {
            continue;
        }
        if (instance.is_visible == RenderInstance::kDecal)
        {
            if (pass_type_ == PassType::kTranslucent)
                decal_draws.push_back(instance_index);
            continue;
        }

        Material const& material = context.scene.materials[instance.material_index];
        bool opaque = material.blend == Material::kOpaque && instance.color[3] >= 1.0f;
        if (pass_type_ == PassType::kOpaque)
        {
            if (opaque)
            {
                // Source disables culling for $nocull materials (e.g. foliage cards).
                bool const nocull = (material.flags & Material::kNoCull) != 0;
                if (nocull != nocull_bound)
                {
                    commands.BindPipeline(nocull ? pipelines.nocull : pipelines.pipeline);
                    commands.BindDescriptorSet(descriptor_set_);
                    nocull_bound = nocull;
                }
                draw_instance(instance_index);
            }
            continue;
        }

        // Full coverage writes depth in the opaque pass. Only the fractional
        // samples are blended over the completed scene in the second pass.
        bool coverage = instance.use_coverage != 0 && material.alpha_test
            && context.scene.coverage_samples > 1;
        if (opaque && !coverage)
        {
            continue;
        }

        auto const& transform = context.scene.transforms[instance.transform_index].m;
        Vector center(transform[3][0], transform[3][1], transform[3][2]);
        if (instance.bone_count == 0 && instance.static_color_offset == UINT32_MAX)
        {
            // Use the center of the first triangle for brush faces whose origin can be far from the face.
            Vector local(0, 0, 0);
            for (uint32_t i = 0; i < 3; ++i)
                local += context.scene.vertices[instance.vertex_offset + context.scene.indices[instance.index_offset + i]].pos;
            local /= 3.0f;
            for (int axis = 0; axis < 3; ++axis)
                center[axis] += local.x * transform[0][axis] + local.y * transform[1][axis] + local.z * transform[2][axis];
        }
        transparent_draws.push_back({instance_index, DotProduct(center - context.camera_origin, context.camera_forward)});
    }

    // Source draws overlays and decals with the opaque world, in creation order.
    gpu::GraphicsPipelinePtr const* bound_decal_pipeline = nullptr;
    for (uint32_t index : decal_draws)
    {
        Material const& material = context.scene.materials[context.scene.instances[index].material_index];
        gpu::GraphicsPipelinePtr const* wanted = (material.flags & Material::kDecalModulate) ? &pipelines.decal_modulate
            : material.blend == Material::kAdditive ? &pipelines.decal_additive : &pipelines.decal;
        if (wanted != bound_decal_pipeline)
        {
            bool const wants_srgb = wanted != &pipelines.decal_modulate;
            if (wants_srgb != srgb_color)
            {
                set_render_targets(wants_srgb);
                srgb_color = wants_srgb;
            }
            commands.BindPipeline(*wanted);
            commands.BindDescriptorSet(descriptor_set_);
            bound_decal_pipeline = wanted;
        }
        draw_instance(index);
    }
    if (pass_type_ == PassType::kTranslucent && !srgb_color)
    {
        set_render_targets(true);
        srgb_color = true;
    }
    if (bound_decal_pipeline)
    {
        commands.BindPipeline(pipelines.pipeline);
        commands.BindDescriptorSet(descriptor_set_);
    }

    std::stable_sort(transparent_draws.begin(), transparent_draws.end(),
        [](TransparentDraw const& a, TransparentDraw const& b) { return a.depth > b.depth; });
    gpu::GraphicsPipelinePtr const* bound = &pipelines.pipeline;
    for (auto const& draw : transparent_draws)
    {
        Material const& material = context.scene.materials[context.scene.instances[draw.index].material_index];
        bool const nocull = (material.flags & Material::kNoCull) != 0;
        gpu::GraphicsPipelinePtr const* wanted = material.blend == Material::kAdditive
            ? (nocull ? &pipelines.additive_nocull : &pipelines.additive)
            : (nocull ? &pipelines.nocull : &pipelines.pipeline);
        if (wanted != bound)
        {
            commands.BindPipeline(*wanted);
            commands.BindDescriptorSet(descriptor_set_);
            bound = wanted;
        }
        draw_instance(draw.index);
    }
}
