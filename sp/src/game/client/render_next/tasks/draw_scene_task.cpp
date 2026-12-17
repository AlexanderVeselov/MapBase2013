#include "cbase.h"
#include "draw_scene_task.h"
#include "../core/render_task_context.h"
#include "../core/render_settings.h"
#include "../backend/render_backend.h"
#include "../core/texture_table.h"
#include "../core/render_scene.h"
#include "../core/render_types.h"

#include <algorithm>

namespace
{
constexpr uint32_t kMaxMaterialTextures = TextureTable::kTextureLimit;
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
    detail_descriptor_set_.reset();
    bound_detail_buffer_ = nullptr;
    if (pipelines_[0].detail)
    {
        detail_descriptor_set_ = pipelines_[0].detail->CreateDescriptorSet();
        detail_descriptor_set_->SetSkipMissingBindings(true);
    }
    for (int i = 0; i < 2; ++i)
    {
        water_descriptor_sets_[i].reset();
        gpu::GraphicsPipelinePtr const& water = i == 0 ? pipelines_[0].water : pipelines_[0].water_cheap;
        if (water)
        {
            water_descriptor_sets_[i] = water->CreateDescriptorSet();
            water_descriptor_sets_[i]->SetSkipMissingBindings(true);
        }
    }
    depth_descriptor_set_.reset();
    if (pipelines_[0].depth)
    {
        depth_descriptor_set_ = pipelines_[0].depth->CreateDescriptorSet();
        depth_descriptor_set_->SetSkipMissingBindings(true);
    }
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
    // The opaque pass shades only the fragments its depth prepass left in the depth buffer.
    pipeline_desc.depth_write_enabled = false;
    pipeline_desc.depth_func = pass_type_ == PassType::kOpaque ? gpu::DepthFunc::kLessEqual : gpu::DepthFunc::kLess;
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
    if (pass_type_ == PassType::kOpaque)
    {
        // Per-light shading is the costliest part of the frame. Without the prepass it ran for
        // every fragment that a nearer one later covered.
        gpu::GraphicsPipelineDesc depth_desc = pipeline_desc;
        depth_desc.ps_filename = "render_depth.ps";
        depth_desc.depth_write_enabled = true;
        depth_desc.depth_func = gpu::DepthFunc::kLess;
        depth_desc.color_blend_attachments.resize(2);
        depth_desc.color_blend_attachments[0].color_write_mask = gpu::kColorWriteNone;
        depth_desc.color_blend_attachments[1].color_write_mask = gpu::kColorWriteNone;
        pipelines.depth = device_->CreateGraphicsPipeline(depth_desc);
        depth_desc.cull_mode = gpu::CullMode::kNone;
        pipelines.depth_nocull = device_->CreateGraphicsPipeline(depth_desc);
    }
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

        // CDetailObjectSystem draws its sprites with UnlitGeneric $translucent $nocull.
        gpu::GraphicsPipelineDesc detail_desc = nocull_desc;
        detail_desc.vs_filename = "render_detail.vs";
        auto& detail_blend = detail_desc.color_blend_attachments[0];
        detail_blend.dst_color_blend_factor = gpu::BlendFactor::kOneMinusSrcAlpha;
        detail_blend.color_write_mask = gpu::kColorWriteR | gpu::kColorWriteG | gpu::kColorWriteB | gpu::kColorWriteA;
        pipelines.detail = device_->CreateGraphicsPipeline(detail_desc);

        // water.cpp: the refraction and reflection pass is opaque and writes depth and the
        // velocity; the envmap pass (DrawCheapWater) blends over it at the same depth.
        gpu::GraphicsPipelineDesc water_desc;
        water_desc.vs_filename = "render_scene.vs";
        water_desc.ps_filename = "render_water.ps";
        water_desc.cull_mode = gpu::CullMode::kBack;
        water_desc.color_attachment_formats = pipeline_desc.color_attachment_formats;
        water_desc.depth_enabled = true;
        water_desc.depth_write_enabled = true;
        water_desc.depth_func = gpu::DepthFunc::kLessEqual;
        water_desc.depth_attachment_format = pipeline_desc.depth_attachment_format;
        pipelines.water = device_->CreateGraphicsPipeline(water_desc);
        water_desc.ps_filename = "render_water_cheap.ps";
        water_desc.color_blend_attachments.resize(2);
        water_desc.color_blend_attachments[1].color_write_mask = gpu::kColorWriteNone;
        pipelines.water_cheap_opaque = device_->CreateGraphicsPipeline(water_desc);
        water_desc.depth_write_enabled = false;
        auto& water_blend = water_desc.color_blend_attachments[0];
        water_blend.blend_enabled = true;
        water_blend.src_color_blend_factor = gpu::BlendFactor::kSrcAlpha;
        water_blend.dst_color_blend_factor = gpu::BlendFactor::kOneMinusSrcAlpha;
        water_blend.color_write_mask = gpu::kColorWriteR | gpu::kColorWriteG | gpu::kColorWriteB;
        pipelines.water_cheap = device_->CreateGraphicsPipeline(water_desc);
    }
}

void DrawSceneTask::UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
    TextureTable const& texture_table)
{
    std::vector<gpu::ImageDescriptor> image_descriptors(kMaxMaterialTextures);
    texture_table.BuildDescriptorArray(kMaxMaterialTextures, image_descriptors);
    std::vector<gpu::ImageDescriptor> cubemap_descriptors(kMaxMaterialTextures);
    texture_table.BuildDescriptorArray(kMaxMaterialTextures, cubemap_descriptors, true);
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

    bound_ids_ = nullptr;
    bound_depth_ids_ = nullptr;
    auto bind = [&](gpu::DescriptorSet& set)
    {
        set.Clear();
        set.BindBuffer(*camera_buffer, 0);
        set.BindBuffer(*scene.transforms.GpuBuffer(), 1);
        set.BindBuffer(*scene.instances.GpuBuffer(), 2);
        set.BindBuffer(*scene.static_colors.GpuBuffer(), 3);
        set.BindBuffer(*scene.bones.GpuBuffer(), 4);
        set.BindBuffer(*scene.ambient_cubes.GpuBuffer(), 5);
        set.BindBuffer(*scene.prev_transforms.GpuBuffer(), 6);
        set.BindBuffer(*scene.prev_bones.GpuBuffer(), 13);
        set.BindBuffer(*scene.lights.GpuBuffer(), 7);
        set.BindBuffer(*scene.materials.GpuBuffer(), 8);
        set.BindBuffer(*scene.shadow_matrices.GpuBuffer(), 9);
        set.BindBuffer(*scene.face_lightmaps.GpuBuffer(), 10);
        set.BindBuffer(*scene.light_styles, 11);
        set.BindBuffer(*scene.runtime_lights, 12);
        set.BindBuffer(*scene.light_grid, 14);
        set.BindBuffer(*scene.local_bindings.GpuBuffer(), 15);
        set.BindImage(*(scene.local_atlas ? scene.local_atlas : scene.fallback_shadowmap_texture), 4, 3);
        set.BindImage(*(scene.flashlight_depth ? scene.flashlight_depth : scene.fallback_shadowmap_texture), 6, 3);
        set.BindImageArray(image_descriptors, 0, 1);
        set.BindSampler(*texture_sampler_, 0, 2);
        texture_table.BindMaterialSamplers(set);
        set.BindSampler(*lightmap_sampler_, 1, 2);
        set.BindSampler(*shadowmap_sampler_, 2, 2);
        set.BindImage(*(scene.lightmap_texture ? scene.lightmap_texture : scene.fallback_lightmap_texture), 0, 3);
        set.BindImage(*(scene.bounce_texture ? scene.bounce_texture : scene.fallback_lightmap_texture), 5, 3);
        set.BindImage(*(scene.no_sun_texture ? scene.no_sun_texture : scene.fallback_lightmap_texture), 1, 3);
        set.BindImageArray(shadowmap_descriptors, 0, 4);
        set.BindImageArray(cubemap_descriptors, 0, 5);
        // Only the opaque pass reads the ray traced sun visibility; until it exists, bind any texture.
        bound_sun_visibility_ = nullptr;
        bound_reflection_ = nullptr;

        if (pass_type_ == PassType::kOpaque)
        {
            gpu::ImagePtr const& placeholder = scene.fallback_lightmap_texture;
            if (placeholder)
            {
                set.BindImage(*placeholder, 2, 3);
                set.BindImage(*placeholder, 3, 3);
                bound_sun_visibility_ = placeholder.get();
                bound_reflection_ = placeholder.get();
            }
        }
    };
    bind(*descriptor_set_);
    if (depth_descriptor_set_)
        bind(*depth_descriptor_set_);
    if (detail_descriptor_set_)
    {
        bind(*detail_descriptor_set_);
        bound_detail_buffer_ = nullptr;
    }
    for (int i = 0; i < 2; ++i)
    {
        bound_water_ids_[i] = nullptr;
        bound_water_images_[i][0] = bound_water_images_[i][1] = nullptr;
        if (!water_descriptor_sets_[i])
            continue;
        bind(*water_descriptor_sets_[i]);
        if (scene.fallback_lightmap_texture)
        {
            water_descriptor_sets_[i]->BindImage(*scene.fallback_lightmap_texture, 7, 3);
            water_descriptor_sets_[i]->BindImage(*scene.fallback_lightmap_texture, 8, 3);
        }
    }
}

void DrawSceneTask::DrawDetailQuads(RenderTaskContext& context, gpu::GraphicsPipelinePtr const& pipeline)
{
    if (!pipeline || !detail_descriptor_set_ || !context.detail_quads || context.detail_quad_count == 0)
        return;

    auto& commands = *context.backend.cmd_buffer;
    size_t const size = size_t(context.detail_quad_count) * sizeof(DetailQuad);
    if (!detail_buffer_ || detail_buffer_->GetSize() < size)
    {
        // Grow by half again so that a slowly growing count does not reallocate every frame.
        detail_buffer_ = device_->CreateBuffer(size + size / 2, sizeof(DetailQuad), gpu::BufferFlags::kNone);
    }
    UploadBufferData(context.backend.device, commands, detail_staging_buffer_, detail_buffer_,
        context.detail_quads, size);
    if (detail_buffer_.get() != bound_detail_buffer_)
    {
        detail_descriptor_set_->BindBuffer(*detail_buffer_, 17);
        bound_detail_buffer_ = detail_buffer_.get();
    }
    commands.BindPipeline(pipeline);
    commands.BindDescriptorSet(detail_descriptor_set_);
    commands.SetRootConstants(&context.detail_material, sizeof(context.detail_material));
    commands.Draw(context.detail_quad_count * 6);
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
    bool const draw_water = pass_type_ == PassType::kTranslucent && context.draw_water && !context.secondary_view
        && pipelines.water;
    if (draw_water)
    {
        // The 8-bit targets hold sRGB, which Source's water samplers decode; the HDR ones are linear.
        gpu::ImagePtr const* images[2] = {&context.water_reflection, &context.water_refraction};
        for (int i = 0; i < 2; ++i)
        {
            gpu::ImagePtr const& image = *images[i];
            if (!image)
                continue;
            TransitionRenderImage(context.backend, image, gpu::ImageLayout::kShaderRead);
            gpu::ImageView view;
            view.srgb = image->GetFormat() == gpu::ImageFormat::kBGRA8_UNorm;
            for (int set = 0; set < 2; ++set)
            {
                if (!water_descriptor_sets_[set] || bound_water_images_[set][i] == image.get())
                    continue;
                water_descriptor_sets_[set]->BindImage(*image, view, 7 + i, 3);
                bound_water_images_[set][i] = image.get();
            }
        }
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
        if (pass_type_ == PassType::kTranslucent)
            DrawDetailQuads(context, pipelines.detail);
        return;
    }

    auto& commands = *context.backend.cmd_buffer;
    enum Variant : uint32_t { kPlain, kNoCull, kAdditive, kAdditiveNoCull, kDecal, kDecalAdditive, kDecalModulate,
        kWater, kWaterCheap, kWaterCheapOpaque };
    gpu::GraphicsPipelinePtr const* const variant_pipelines[] = {&pipelines.pipeline, &pipelines.nocull,
        &pipelines.additive, &pipelines.additive_nocull, &pipelines.decal, &pipelines.decal_additive,
        &pipelines.decal_modulate, &pipelines.water, &pipelines.water_cheap, &pipelines.water_cheap_opaque};

    struct TransparentDraw { uint32_t index; float depth; bool view_model; };
    std::vector<TransparentDraw> transparent_draws;
    std::vector<uint32_t> decal_draws;
    std::vector<uint32_t> water_draws;
    draws_.Clear();
    auto visit = [&](uint32_t instance_index)
    {
        RenderInstance const& instance = context.scene.instances[instance_index];
        if (!context.scene.InActiveWorld(instance_index) || instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
            || instance.is_visible == RenderInstance::kShadowOnly
            || (instance.is_visible == RenderInstance::kViewModel && context.secondary_view))
        {
            return;
        }
        if (instance.is_visible == RenderInstance::kDecal)
        {
            if (pass_type_ == PassType::kTranslucent)
                decal_draws.push_back(instance_index);
            return;
        }
        if (instance.is_visible == RenderInstance::kWater)
        {
            if (draw_water)
                water_draws.push_back(instance_index);
            return;
        }

        Material const& material = context.scene.materials[instance.material_index];
        bool opaque = material.blend == Material::kOpaque && instance.color[3] >= 1.0f;
        if (pass_type_ == PassType::kOpaque)
        {
            // Source disables culling for $nocull materials (e.g. foliage cards).
            if (opaque)
                draws_.Add(instance_index, instance, (material.flags & Material::kNoCull) ? kNoCull : kPlain);
            return;
        }

        // Full coverage writes depth in the opaque pass. Only the fractional
        // samples are blended over the completed scene in the second pass.
        bool coverage = instance.use_coverage != 0 && material.alpha_test
            && context.scene.coverage_samples > 1;
        if (opaque && !coverage)
        {
            return;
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
        transparent_draws.push_back({instance_index, DotProduct(center - context.camera_origin, context.camera_forward),
            instance.is_visible == RenderInstance::kViewModel});
    };
    // Opaque draws need no order: instances with the same geometry are drawn together.
    if (pass_type_ == PassType::kOpaque)
        ForEachInstanceGrouped(context.scene, 0, context.scene.instances.Size(), visit);
    else
        for (uint32_t instance_index = 0; instance_index < context.scene.instances.Size(); ++instance_index)
            visit(instance_index);

    // Source draws overlays and decals with the opaque world, in creation order.
    for (uint32_t index : decal_draws)
    {
        RenderInstance const& instance = context.scene.instances[index];
        Material const& material = context.scene.materials[instance.material_index];
        draws_.Add(index, instance, (material.flags & Material::kDecalModulate) ? kDecalModulate
            : material.blend == Material::kAdditive ? kDecalAdditive : kDecal);
    }
    // Source draws the water surface after the opaque world, before the entities' translucents;
    // each surface's envmap pass follows its refraction and reflection pass.
    for (uint32_t index : water_draws)
    {
        RenderInstance const& instance = context.scene.instances[index];
        if (context.scene.materials[instance.material_index].water_flags & Material::kWaterExpensive)
            draws_.Add(index, instance, kWater);
    }
    for (uint32_t index : water_draws)
    {
        RenderInstance const& instance = context.scene.instances[index];
        uint32_t const flags = context.scene.materials[instance.material_index].water_flags;
        if (flags & Material::kWaterCheap)
            draws_.Add(index, instance, (flags & Material::kWaterCheapBlend) ? kWaterCheap : kWaterCheapOpaque);
    }
    uint32_t const decal_draw_end = draws_.DrawCount();

    // CViewRender::DrawViewModels draws the view models after all of the scene's translucents.
    std::stable_sort(transparent_draws.begin(), transparent_draws.end(),
        [](TransparentDraw const& a, TransparentDraw const& b)
        { return a.view_model != b.view_model ? b.view_model : a.depth > b.depth; });
    for (auto const& draw : transparent_draws)
    {
        RenderInstance const& instance = context.scene.instances[draw.index];
        Material const& material = context.scene.materials[instance.material_index];
        bool const nocull = (material.flags & Material::kNoCull) != 0;
        draws_.Add(draw.index, instance, material.blend == Material::kAdditive
            ? (nocull ? kAdditiveNoCull : kAdditive) : (nocull ? kNoCull : kPlain));
    }
    if (draws_.DrawCount() == 0)
    {
        if (pass_type_ == PassType::kTranslucent)
            DrawDetailQuads(context, pipelines.detail);
        return;
    }

    draws_.Sync(context.backend.device, commands, context.settings.indirect_draws);
    draws_.Bind(*descriptor_set_, bound_ids_);
    for (int i = 0; i < 2; ++i)
        if (water_descriptor_sets_[i])
            draws_.Bind(*water_descriptor_sets_[i], bound_water_ids_[i]);
    commands.SetVertexBuffer(vertex_buffer, sizeof(Vertex));
    commands.SetIndexBuffer(index_buffer);
    if (pass_type_ == PassType::kOpaque && pipelines.depth && depth_descriptor_set_)
    {
        draws_.Bind(*depth_descriptor_set_, bound_depth_ids_);
        for (uint32_t first = 0; first < draws_.DrawCount();)
        {
            uint32_t const end = draws_.VariantEnd(first);
            auto const& pipeline = draws_[first].variant == kNoCull ? pipelines.depth_nocull : pipelines.depth;
            commands.BindPipeline(pipeline);
            commands.BindDescriptorSet(depth_descriptor_set_);
            draws_.RecordRange(context.backend, pipeline, depth_descriptor_set_, first, end);
            first = end;
        }
    }
    // Detail sprites follow the decals and precede the sorted translucent surfaces.
    bool details_drawn = pass_type_ != PassType::kTranslucent;
    auto draw_details = [&]()
    {
        if (details_drawn)
            return;
        details_drawn = true;
        if (!srgb_color)
        {
            set_render_targets(true);
            srgb_color = true;
        }
        DrawDetailQuads(context, pipelines.detail);
    };
    for (uint32_t first = 0; first < draws_.DrawCount();)
    {
        if (first >= decal_draw_end)
            draw_details();
        uint32_t const variant = draws_[first].variant;
        uint32_t const end = draws_.VariantEnd(first);
        // DecalModulate writes the gamma-space framebuffer; every other blended draw writes linear color.
        bool const wants_srgb = variant != kDecalModulate;
        if (pass_type_ == PassType::kTranslucent && wants_srgb != srgb_color)
        {
            set_render_targets(wants_srgb);
            srgb_color = wants_srgb;
        }
        auto const& pipeline = *variant_pipelines[variant];
        gpu::DescriptorSetPtr const& set = variant == kWater ? water_descriptor_sets_[0]
            : variant == kWaterCheap || variant == kWaterCheapOpaque ? water_descriptor_sets_[1] : descriptor_set_;
        commands.BindPipeline(pipeline);
        commands.BindDescriptorSet(set);
        draws_.RecordRange(context.backend, pipeline, set, first, end);
        first = end;
    }
    draw_details();
}
