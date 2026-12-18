#include "cbase.h"
#include "renderer.h"
#include "frame_timing.h"
#include "log.h"
#include "output_target.h"
#include "render_task_context.h"
#include "texture_table.h"
#include "../backend/gpu_scene_resources.h"

#include <algorithm>
#include <cmath>
#include <cstring>

void Renderer::CreateDevice(OutputTarget& output, char const* shader_source_file)
{
    InitializeRenderBackend(shader_source_file, output, backend_, backend_resources_);
    EnsureRenderCommandBuffer(backend_);
}

void Renderer::Initialize(TextureTable const& textures)
{
    textures_ = &textures;
    EnsureRenderCommandBuffer(backend_);
    scene_.EnsureFallbackTextures(backend_.device, *backend_.cmd_buffer, backend_.image_layouts);
    scene_.transforms.Append(MakeIdentitySceneTransform());
    scene_.transforms.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.prev_transforms.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.prev_bones.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.bones.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.static_colors.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.ambient_cubes.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.lights.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.local_bindings.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.light_grid = backend_.device->CreateBuffer(sizeof(uint32_t), sizeof(uint32_t),
        gpu::BufferFlags::kShaderResource);
    scene_.shadow_matrices.Append(MakeIdentityShadowMatrix());
    scene_.shadow_matrices.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.instances.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.materials.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.face_lightmaps.Sync(backend_.device, *backend_.cmd_buffer);
    UploadLightStyles(nullptr);
    UploadDynamicLights(nullptr, 0);
    sky_render_task_.Initialize(backend_.device, backend_resources_, scene_, textures);
    render_shadowmaps_task_.Initialize(backend_.device, scene_, textures);
    ray_tracing_task_.Initialize(backend_.device);
    draw_opaque_scene_task_.Initialize(backend_.device, backend_resources_.camera_buffer, scene_, DrawSceneTask::PassType::kOpaque);
    draw_translucent_scene_task_.Initialize(backend_.device, backend_resources_.camera_buffer, scene_, DrawSceneTask::PassType::kTranslucent);
    taa_task_.Initialize(backend_.device);
    post_process_task_.Initialize(backend_.device);
    auto_exposure_task_.Initialize(backend_.device);
    copy_depth_task_.Initialize(backend_.device);
    SubmitRenderCommandsAndWait(backend_);
    draw_opaque_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, textures);
    draw_translucent_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, textures);
    render_shadowmaps_task_.UpdateSceneBindings(scene_, textures);
    sky_render_task_.UpdateBindings(backend_resources_, scene_, textures);
    bound_texture_count_ = textures.GetTextureCount();
    render_graph_.Reset();
    render_graph_.AddTask(render_shadowmaps_task_);
    render_graph_.AddTask(ray_tracing_task_);
    render_graph_.AddTask(sky_render_task_);
    render_graph_.AddTask(draw_opaque_scene_task_);
    render_graph_.AddTask(draw_translucent_scene_task_);
    render_graph_.AddTask(taa_task_);
    render_graph_.AddTask(post_process_task_);
    render_graph_.AddTask(auto_exposure_task_);
    render_graph_.AddTask(copy_depth_task_);

    for (RenderBackendResources* resources : {&reflection_resources_, &refraction_resources_, &skybox_resources_})
    {
        resources->camera_buffer = backend_resources_.camera_buffer;
        resources->camera_staging_buffer = backend_resources_.camera_staging_buffer;
        resources->inverse_view_proj_buffer = backend_resources_.inverse_view_proj_buffer;
        resources->inverse_view_proj_staging_buffer = backend_resources_.inverse_view_proj_staging_buffer;
    }
    secondary_graph_.Reset();
    secondary_graph_.AddTask(sky_render_task_);
    secondary_graph_.AddTask(draw_opaque_scene_task_);
    secondary_graph_.AddTask(draw_translucent_scene_task_);
    secondary_graph_.AddTask(taa_task_);
    secondary_graph_.AddTask(post_process_task_);
    secondary_graph_.AddTask(copy_depth_task_);
}

void Renderer::Shutdown()
{
    backend_.cmd_buffer.reset();
    if (backend_.device)
        backend_.device->WaitIdle();
    ClearSharedTargets(backend_resources_);
    ClearSharedTargets(reflection_resources_);
    ClearSharedTargets(refraction_resources_);
    ClearSharedTargets(skybox_resources_);
}

void Renderer::ReleaseLevelTargets()
{
    backend_resources_.scene_color_texture.reset();
    backend_resources_.velocity_texture.reset();
    backend_resources_.depth_texture.reset();
    for (RenderBackendResources* resources : {&reflection_resources_, &refraction_resources_, &skybox_resources_})
    {
        resources->scene_color_texture.reset();
        resources->hdr_color_texture.reset();
        resources->velocity_texture.reset();
        resources->depth_texture.reset();
    }
    taa_task_.ResetHistory(backend_);
    render_shadowmaps_task_.ResetLevel();
    backend_.image_layouts.clear();
    ray_tracing_task_.Reset();
}

void Renderer::BeginSceneLoad()
{
    EnsureRenderCommandBuffer(backend_);
    ReleaseLevelTargets();
    scene_.Reset();
    bound_texture_count_ = 0;
    has_previous_view_projection_ = false;
}

void Renderer::FinishSceneLoad(RenderSettings const& settings, FrameInputs const& inputs)
{
    EnsureRenderCommandBuffer(backend_);
    SyncRenderSceneToGpu(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_);
    UploadLightStyles(inputs.light_styles);
    UploadDynamicLights(inputs.dynamic_lights, inputs.dynamic_light_count);
    shadow_warning_ = false;
    RenderShadowmapsTask::Modes const modes =
        RenderShadowmapsTask::SelectModes(scene_, settings.shadows.sun != 0, settings.shadows.local);
    shadowmaps_enabled_ = modes.sun;
    ConfigureShadowmaps(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_, modes.sun, modes.local);
    if (shadowmaps_enabled_)
        rn::Log(rn::LogLevel::kInfo, "RenderNext CSM: .nosun near, .rt far, %u cascades at %u x %u.\n",
            RenderScene::kMaxShadowmaps, RenderScene::kShadowmapResolution, RenderScene::kShadowmapResolution);
    UpdateDrawBindings();
    sky_render_task_.UpdateBindings(backend_resources_, scene_, *textures_);
    bound_texture_count_ = textures_->GetTextureCount();
    SubmitRenderCommandsAndWait(backend_);
}

void Renderer::UnloadScene()
{
    // Nothing recorded may reference the resources released below.
    if (backend_.cmd_buffer)
        SubmitRenderCommandsAndWait(backend_);
    backend_.graphics_queue->WaitIdle();
    ReleaseLevelTargets();
    // Reset() keeps the vectors' capacity. Replace the scene to return its memory.
    scene_ = RenderScene{};
    bound_texture_count_ = 0;
    has_previous_view_projection_ = false;
}

void Renderer::ReloadLightmaps()
{
    EnsureRenderCommandBuffer(backend_);
    UploadLightmapPair(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_);
    UpdateDrawBindings();
    ResetHistory();
}

void Renderer::BeginEntityUpdate()
{
    EnsureRenderCommandBuffer(backend_);
    entity_buffer_sizes_ = {
        scene_.transforms.GpuBuffer()->GetSize(), scene_.instances.GpuBuffer()->GetSize(),
        scene_.prev_transforms.GpuBuffer()->GetSize(), scene_.prev_bones.GpuBuffer()->GetSize(),
        scene_.bones.GpuBuffer()->GetSize(), scene_.ambient_cubes.GpuBuffer()->GetSize(),
        scene_.static_colors.GpuBuffer()->GetSize(), scene_.materials.GpuBuffer()->GetSize()
    };
    entity_texture_count_ = textures_->GetTextureCount();
    if (!has_previous_view_projection_ && scene_.track_motion)
        scene_.motion_history = {};
}

void Renderer::FinishEntityUpdate()
{
    frame_timing::Scope sync_scope("Sync");
    scene_.transforms.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.prev_transforms.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.prev_bones.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.bones.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.static_colors.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.ambient_cubes.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.lights.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.instances.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.materials.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.vertices.Sync(backend_.device, *backend_.cmd_buffer);
    scene_.indices.Sync(backend_.device, *backend_.cmd_buffer);
    std::array<uint64_t, 8> const buffer_sizes = {
        scene_.transforms.GpuBuffer()->GetSize(), scene_.instances.GpuBuffer()->GetSize(),
        scene_.prev_transforms.GpuBuffer()->GetSize(), scene_.prev_bones.GpuBuffer()->GetSize(),
        scene_.bones.GpuBuffer()->GetSize(), scene_.ambient_cubes.GpuBuffer()->GetSize(),
        scene_.static_colors.GpuBuffer()->GetSize(), scene_.materials.GpuBuffer()->GetSize()
    };
    uint32_t const texture_count = textures_->GetTextureCount();
    if (buffer_sizes != entity_buffer_sizes_ || texture_count != entity_texture_count_ || texture_count != bound_texture_count_)
    {
        frame_timing::Scope t("Rebind");
        UpdateDrawBindings();
        sky_render_task_.UpdateBindings(backend_resources_, scene_, *textures_);
        bound_texture_count_ = texture_count;
    }
}

WorldPartition::Id Renderer::WorldAt(float const* point, RenderSettings const& settings) const
{
    return settings.world_partition ? scene_.partition.AtPoint(point) : 0;
}

bool Renderer::BeginMainView(OutputTarget& output, RenderSettings const& settings, bool preserve_background)
{
    // HDR: the host's background (its 3D skybox) becomes part of the scene color, so exposure, TAA
    // and the post-processing see the whole view.
    hdr_ = settings.hdr;
    if (!output.PrepareFrame(*backend_.device, backend_resources_.color_texture, backend_resources_.shared_depth_texture,
        hdr_ && preserve_background ? &backend_resources_.background_texture : nullptr))
    {
        ResetHistory();
        return false;
    }

    if (ResizeRenderTargets(backend_, backend_resources_, backend_resources_.color_texture->GetWidth(),
        backend_resources_.color_texture->GetHeight(), hdr_))
        ResetHistory();
    return true;
}

void Renderer::SelectMainView(RenderSettings const& settings, Vector const& origin, Flashlight const* flashlight)
{
    WorldPartition::Id const world = WorldAt(origin.Base(), settings);
    if (world != scene_.active_world)
    {
        scene_.active_world = world;
        ResetHistory();
    }
    { frame_timing::Scope t("RefreshShadowmaps"); RefreshShadowmaps(settings); }
    if (flashlight && flashlight->shadows && EnsureFlashlightShadowmap(backend_.device, scene_))
        UpdateDrawBindings();
}

void Renderer::SelectFeatures(RenderSettings const& settings)
{
    rt_sun_shadows_ = shadowmaps_enabled_ && settings.shadows.sun == 2 && ray_tracing_task_.IsAvailable();
    rt_reflections_ = settings.rt.reflections != 0 && ray_tracing_task_.IsAvailable();
    int const rt_debug = int(settings.rt.reflections_debug);
    int const view = scene_.local_atlas && settings.shadows.local_debug ? 10 : !rt_reflections_ ? 0
        : rt_debug ? rt_debug + 1 : settings.rt.reflections == 2 ? 1 : 0;
    if (view != debug_view_)
        taa_task_.ResetHistory(backend_);
    debug_view_ = view;
    taa_enabled_ = settings.taa.enabled && !debug_view_;
    bloom_enabled_ = hdr_ && !debug_view_ && settings.post.bloom;
    auto_exposure_ = hdr_ && !debug_view_ ? settings.exposure.mode : 0u;
}

void Renderer::DrawMainView(OutputTarget& output, ViewDesc const& view, FrameInputs const& inputs,
    RenderSettings const& settings)
{
    bool const first_frame = !has_previous_view_projection_;
    UploadLightStyles(inputs.light_styles);
    UploadDynamicLights(inputs.dynamic_lights, inputs.dynamic_light_count);
    SelectFeatures(settings);
    { frame_timing::Scope t("PrepareFrame"); PrepareFrame(view, inputs, settings, backend_resources_, false); }
    DrawScene(view.preserve_background, inputs, settings, backend_resources_, false);
    { frame_timing::Scope t("Finalize+GPU wait"); FinalizeFrame(output, view.preserve_background, inputs, backend_resources_, false); }
    debug_frame_ = debug_view_ ? int64_t(inputs.frame_index) : -1;
    ClearSharedTargets(backend_resources_);
    if (first_frame)
        rn::Log(rn::LogLevel::kDeveloper, "RenderNext: composited the first frame into Source.\n");
}

RenderBackendResources& Renderer::Resources(ViewKind kind)
{
    switch (kind)
    {
    case ViewKind::kReflection: return reflection_resources_;
    case ViewKind::kRefraction: return refraction_resources_;
    case ViewKind::kSkybox: return skybox_resources_;
    default: return backend_resources_;
    }
}

bool Renderer::BeginSecondaryView(OutputTarget& output, ViewKind kind)
{
    RenderBackendResources& resources = Resources(kind);
    if (!output.PrepareFrame(*backend_.device, resources.color_texture, resources.shared_depth_texture, nullptr))
        return false;
    ResizeRenderTargets(backend_, resources, resources.color_texture->GetWidth(), resources.color_texture->GetHeight(),
        hdr_ && kind != ViewKind::kSkybox);
    return true;
}

void Renderer::DrawSecondaryView(OutputTarget& output, ViewKind kind, ViewDesc const& view, FrameInputs const& inputs,
    RenderSettings const& settings, WorldPartition::Id world)
{
    bool const skybox = kind == ViewKind::kSkybox;
    bool const refraction = kind == ViewKind::kRefraction;
    RenderBackendResources& resources = Resources(kind);
    UploadLightStyles(inputs.light_styles);
    UploadDynamicLights(inputs.dynamic_lights, inputs.dynamic_light_count);
    // The 3D skybox becomes the main view's background, which it decodes as Source's 8-bit output.
    bool const hdr = hdr_;
    if (skybox)
        hdr_ = false;
    { frame_timing::Scope t(skybox ? "SkyPrepare" : refraction ? "RefrPrepare" : "ReflPrepare"); PrepareFrame(view, inputs, settings, resources, true); }
    auto const previous_world = scene_.active_world;
    scene_.active_world = world;
    DrawScene(false, inputs, settings, resources, true);
    scene_.active_world = previous_world;
    hdr_ = hdr;
    { frame_timing::Scope t(skybox ? "SkySubmit+wait" : refraction ? "RefrSubmit+wait" : "ReflSubmit+wait"); FinalizeFrame(output, false, inputs, resources, true); }
    ClearSharedTargets(resources);
}

void Renderer::AbortView(ViewKind kind)
{
    backend_.cmd_buffer.reset();
    ClearSharedTargets(Resources(kind));
}

void Renderer::ResetHistory()
{
    taa_task_.ResetHistory(backend_);
    has_previous_view_projection_ = false;
}

gpu::PipelineReloadResult Renderer::ReloadPipelines()
{
    gpu::PipelineReloadResult result = backend_.device->ReloadPipelines();
    scene_.local_static_depth = {};
    UpdateDrawBindings();
    return result;
}

void Renderer::ClearSharedTargets(RenderBackendResources& resources)
{
    backend_.image_layouts.erase(resources.color_texture.get());
    backend_.image_layouts.erase(resources.shared_depth_texture.get());
    backend_.image_layouts.erase(resources.background_texture.get());
    resources.color_texture.reset();
    resources.shared_depth_texture.reset();
    resources.background_texture.reset();
}

void Renderer::RefreshShadowmaps(RenderSettings const& settings)
{
    bool const requested = settings.shadows.sun != 0;
    RenderShadowmapsTask::Modes const modes =
        RenderShadowmapsTask::SelectModes(scene_, requested, settings.shadows.local);
    bool const enabled = modes.sun;
    bool const local = modes.local;
    if (requested && !enabled && !local && !shadow_warning_)
        rn::Log(rn::LogLevel::kWarning, "RenderNext: no usable dynamic lighting layers. Keeping baked light.\n");
    shadow_warning_ = requested && !enabled && !local;
    if (enabled == shadowmaps_enabled_ && local == bool(scene_.local_atlas))
        return;

    EnsureRenderCommandBuffer(backend_);
    ConfigureShadowmaps(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_, enabled, local);
    shadowmaps_enabled_ = enabled;
    UpdateDrawBindings();
    taa_task_.ResetHistory(backend_);
    rn::Log(rn::LogLevel::kInfo, "RenderNext shadows: sun %s, local %s.\n", enabled ? "on" : "off", local ? "on" : "off");
}

void Renderer::UpdateDrawBindings()
{
    draw_opaque_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, *textures_);
    draw_translucent_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, *textures_);
    if (shadowmaps_enabled_ || scene_.local_atlas)
        render_shadowmaps_task_.UpdateSceneBindings(scene_, *textures_);
    ray_tracing_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, *textures_);
}

void Renderer::UploadLightStyles(float const* values)
{
    std::array<float, LightmapAtlas::kStyleCount> styles = {};
    if (values)
        std::copy_n(values, styles.size(), styles.begin());

    if (scene_.light_styles && styles == light_style_values_)
        return;

    if (!scene_.light_styles)
        scene_.light_styles = backend_.device->CreateBuffer(sizeof(styles), sizeof(float), gpu::BufferFlags::kShaderResource);
    EnsureRenderCommandBuffer(backend_);
    UploadBufferData(backend_.device, *backend_.cmd_buffer, light_style_staging_buffer_, scene_.light_styles,
        styles.data(), sizeof(styles));
    light_style_values_ = styles;
}

void Renderer::UploadDynamicLights(RuntimeLight const* lights, uint32_t count)
{
    if (!scene_.runtime_lights)
        scene_.runtime_lights = backend_.device->CreateBuffer(kMaxDynamicLights * sizeof(RuntimeLight), sizeof(RuntimeLight),
            gpu::BufferFlags::kShaderResource);

    dynamic_light_count_ = (std::min)(count, kMaxDynamicLights);
    if (dynamic_light_count_ > 0)
    {
        EnsureRenderCommandBuffer(backend_);
        UploadBufferData(backend_.device, *backend_.cmd_buffer, dynamic_light_staging_buffer_, scene_.runtime_lights,
            lights, dynamic_light_count_ * sizeof(RuntimeLight));
    }
}

void Renderer::PrepareFrame(ViewDesc const& view, FrameInputs const& inputs, RenderSettings const& settings,
    RenderBackendResources& resources, bool secondary)
{
    struct CameraFrameData
    {
        VMatrix current_view_projection;
        VMatrix previous_view_projection;
        uint32_t shadow_light_count;
        uint32_t fog_mode;
        float fog_start;
        float fog_end;
        float fog_color[3];
        float fog_z;
        Vector camera_origin;
        float fog_max_density;
        uint32_t dynamic_light_count;
        uint32_t directional_light_count;
        float linear_tone_scale;
        uint32_t coverage_samples;
        Vector2D jitter_ndc;
        uint32_t fullbright;
        float fog_depth_bias;
        Vector camera_forward;
        float fog_depth_scale;
        uint32_t sun_shadow_mode;
        uint32_t rt_reflections;
        uint32_t hdr_output;
        uint32_t local_flags;
        VMatrix flashlight_matrix;
        Vector flashlight_origin;
        uint32_t flashlight_flags;
        float flashlight_attenuation[4];
        Vector flashlight_color;
        uint32_t flashlight_texture;
        float flashlight_shadow_atten;
        float flashlight_filter;
        uint32_t flashlight_slot;
        float clip_z;
        VMatrix view_model_view_projection;
        VMatrix previous_view_model_view_projection;
        float clip_sign;
        float water_reflect_scale;
        float water_overbright;
        float time;
    };
    static_assert(sizeof(CameraFrameData) == 512 && sizeof(CameraFrameData) <= 512, "CameraCB layout and render_backend.cpp camera_size");

    viewport_width_ = resources.color_texture->GetWidth();
    viewport_height_ = resources.color_texture->GetHeight();
    EnsureRenderCommandBuffer(backend_);
    backend_.cmd_buffer->SetViewport(gpu::Viewport{0.0f, 0.0f, static_cast<float>(viewport_width_),
        static_cast<float>(viewport_height_), 0.0f, 1.0f});
    backend_.cmd_buffer->SetScissor(gpu::Rect{0, 0, static_cast<int32_t>(viewport_width_), static_cast<int32_t>(viewport_height_)});

    // The host continues drawing into this depth buffer using its own camera.
    // Keep DX12 on the same projection and sample grid for the shared view.
    tan_half_fov_ = view.tan_half_fov;
    camera_origin_ = view.origin;
    camera_forward_ = view.forward;
    camera_right_ = view.right;
    camera_up_ = view.up;

    VMatrix inverse_view_projection_matrix;
    MatrixInverseGeneral(view.view_projection, inverse_view_projection_matrix);
    MatrixTranspose(inverse_view_projection_matrix, inverse_view_projection_matrix);
    VMatrix current_view_projection;
    MatrixTranspose(view.view_projection, current_view_projection);
    // The main view's matrix becomes the previous one of the next frame.
    if (!secondary)
        current_view_projection_matrix_ = current_view_projection;

    // TAA: offset the rasterized positions by a sub-pixel Halton sample. Velocity and every
    // matrix shared with the host stay unjittered; the depth copy removes the offset again.
    jitter_ndc_.Init(0.0f, 0.0f);
    if (taa_enabled_ && !secondary)
        jitter_ndc_ = taa_task_.NextJitter(viewport_width_, viewport_height_);

    // Maps current clip-space positions to the previous frame (row-vector convention like the shaders).
    VMatrix previous_view_projection;
    MatrixTranspose(has_previous_view_projection_ && !secondary ? previous_view_projection_matrix_ : current_view_projection,
        previous_view_projection);
    VMatrix clip_reprojection;
    MatrixMultiply(previous_view_projection, inverse_view_projection_matrix.Transpose(), clip_reprojection);
    MatrixTranspose(clip_reprojection, clip_reprojection_matrix_);

    CameraFrameData camera_frame_data = {};
    camera_frame_data.current_view_projection = current_view_projection;
    camera_frame_data.previous_view_projection = has_previous_view_projection_ && !secondary
        ? previous_view_projection_matrix_
        : current_view_projection;
    camera_frame_data.shadow_light_count = scene_.shadowmap_textures.empty() ? 0 : scene_.lights.Size();
    // The water reflection keeps only static shadows, like Source's: the cascades and the local
    // shadow atlas are fitted to the main camera, so it takes the lightmaps and the models' baked
    // lighting instead.
    camera_frame_data.sun_shadow_mode = camera_frame_data.shadow_light_count == 0 || secondary ? 0u
        : rt_sun_shadows_ ? 2u : 1u;
    camera_frame_data.rt_reflections = !rt_reflections_ || secondary ? 0u
        : settings.rt.reflections_debug != 0 ? 3u
        : settings.rt.reflections;
    camera_frame_data.hdr_output = hdr_ ? 1u : 0u;
    camera_frame_data.local_flags = scene_.local_atlas && !secondary ? scene_.lightmap_atlas.world_light_count : 0;
    if (debug_view_ == 10 && !secondary) camera_frame_data.local_flags |= 65536u;
    camera_frame_data.clip_z = view.clip_z;
    camera_frame_data.clip_sign = view.clip_sign;
    // water.cpp: with integer HDR the reflection target is rendered at 1/4 and the tint undoes it.
    // The HDR path keeps the reflection at full exposure (view_output_scale_ scales only its output).
    camera_frame_data.water_reflect_scale = hdr_ ? 1.0f : view.water_overbright;
    camera_frame_data.water_overbright = view.water_overbright;
    camera_frame_data.time = inputs.time;
    view_clear_to_fog_ = view.clear_to_fog;
    for (int i = 0; i < 3; ++i)
        view_fog_color_[i] = view.fog_color[i];
    VMatrix view_model;
    MatrixTranspose(view.view_model_projection, view_model);
    camera_frame_data.view_model_view_projection = view_model;
    camera_frame_data.previous_view_model_view_projection = has_previous_view_projection_ && !secondary
        ? previous_view_model_matrix_ : view_model;
    if (!secondary)
        current_view_model_matrix_ = view_model;
    if (Flashlight const* flashlight = inputs.flashlight)
    {
        VMatrix world_to_texture;
        std::memcpy(world_to_texture.Base(), flashlight->world_to_texture, sizeof(flashlight->world_to_texture));
        MatrixTranspose(world_to_texture, camera_frame_data.flashlight_matrix);
        camera_frame_data.flashlight_origin.Init(flashlight->origin[0], flashlight->origin[1], flashlight->origin[2]);
        bool const shadows = flashlight->shadows && scene_.flashlight_depth;
        camera_frame_data.flashlight_flags = 1u | (shadows ? 2u : 0u);
        for (int i = 0; i < 3; ++i)
            camera_frame_data.flashlight_attenuation[i] = flashlight->attenuation[i];
        camera_frame_data.flashlight_attenuation[3] = flashlight->far_z;
        camera_frame_data.flashlight_color.Init(flashlight->color[0], flashlight->color[1], flashlight->color[2]);
        camera_frame_data.flashlight_texture = inputs.flashlight_texture;
        camera_frame_data.flashlight_shadow_atten = flashlight->shadow_atten;
        camera_frame_data.flashlight_filter = flashlight->shadow_filter;
        camera_frame_data.flashlight_slot = scene_.flashlight_slot;
    }
    camera_frame_data.fog_mode = view.fog_mode;
    camera_frame_data.fog_start = view.fog_start;
    camera_frame_data.fog_end = view.fog_end;
    camera_frame_data.fog_z = view.fog_z;
    for (int i = 0; i < 3; ++i)
        camera_frame_data.fog_color[i] = view.fog_color[i];
    camera_frame_data.camera_origin = camera_origin_;
    camera_frame_data.fog_max_density = view.fog_max_density;
    // DX9 range fog uses the clip-space z of the D3D projection: (depth - near) * far / (far - near).
    camera_frame_data.camera_forward = camera_forward_;
    float const z_near = view.z_near;
    float const z_far = (std::max)(view.z_far, z_near + 1.0f);
    camera_frame_data.fog_depth_scale = z_far / (z_far - z_near);
    camera_frame_data.fog_depth_bias = -z_near * camera_frame_data.fog_depth_scale;
    camera_frame_data.dynamic_light_count = dynamic_light_count_;
    camera_frame_data.directional_light_count = scene_.lights.Size();
    scene_.coverage_samples = view.coverage_samples;
    camera_frame_data.coverage_samples = scene_.coverage_samples;
    camera_frame_data.jitter_ndc = secondary ? Vector2D(0.0f, 0.0f) : jitter_ndc_;
    camera_frame_data.fullbright = view.fullbright;
    camera_frame_data.linear_tone_scale = view.exposure;

    // The view's exposure scale: the 8-bit path applies it to the lighting. The HDR path tone maps
    // at the full exposure and scales the result, so the curve sees the same values as in the main view.
    view_output_scale_ = 1.0f;
    if (view.exposure_scale != 1.0f)
    {
        if (hdr_)
            view_output_scale_ = view.exposure_scale;
        else
            camera_frame_data.linear_tone_scale *= view.exposure_scale;
    }

    scene_.sky_exposure = camera_frame_data.linear_tone_scale;
    if (!secondary)
        frame_exposure_ = camera_frame_data.linear_tone_scale;
    UploadBufferData(backend_.device, *backend_.cmd_buffer, resources.camera_staging_buffer,
        resources.camera_buffer, &camera_frame_data, sizeof(camera_frame_data));
    UploadBufferData(backend_.device, *backend_.cmd_buffer, resources.inverse_view_proj_staging_buffer,
        resources.inverse_view_proj_buffer, inverse_view_projection_matrix.Base(), sizeof(VMatrix));

    TransitionRenderImage(backend_, resources.depth_texture, gpu::ImageLayout::kRenderTarget);
}

void Renderer::DrawScene(bool preserve_background, FrameInputs const& inputs, RenderSettings const& settings,
    RenderBackendResources& resources, bool secondary)
{
    RenderTaskContext task_context{backend_, resources, scene_, settings, tan_half_fov_,
        viewport_width_, viewport_height_, shadowmaps_enabled_, preserve_background, camera_origin_, camera_forward_,
        camera_right_, camera_up_,
        &clip_reprojection_matrix_, secondary ? Vector2D(0.0f, 0.0f) : jitter_ndc_, taa_enabled_ && !secondary};
    task_context.secondary_view = secondary;
    task_context.debug_view = debug_view_ != 0 && !secondary;
    task_context.rt_sun_shadows = rt_sun_shadows_ && !secondary;
    task_context.rt_reflections = rt_reflections_ && !secondary;
    task_context.flashlight = inputs.flashlight;
    task_context.hdr = hdr_;
    task_context.auto_exposure = secondary ? 0u : auto_exposure_;
    task_context.exposure = frame_exposure_;
    task_context.bloom_enabled = bloom_enabled_ && !secondary;
    task_context.bloom_amount = inputs.bloom_amount;
    task_context.output_scale = view_output_scale_;
    task_context.clear_to_fog = secondary && view_clear_to_fog_;
    for (int i = 0; i < 3; ++i)
        task_context.fog_color[i] = view_fog_color_[i];
    task_context.frame_index = inputs.frame_index;
    task_context.frame_time = inputs.frame_time;
    if (!secondary)
    {
        task_context.draw_water = inputs.draw_water;
        task_context.water_reflection = reflection_resources_.scene_color_texture;
        task_context.water_refraction = refraction_resources_.scene_color_texture;
        task_context.detail_quads = inputs.detail_quads;
        task_context.detail_quad_count = inputs.detail_quad_count;
        task_context.detail_material = inputs.detail_material;
    }
    (secondary ? secondary_graph_ : render_graph_).Execute(task_context);
}

void Renderer::FinalizeFrame(OutputTarget& output, bool preserve_background, FrameInputs const& inputs,
    RenderBackendResources& resources, bool secondary)
{
    // GpuApi maps kUndefined to DX12 COMMON. Return both imports to it before the host reads them.
    TransitionRenderImage(backend_, resources.color_texture, gpu::ImageLayout::kUndefined);
    TransitionRenderImage(backend_, resources.shared_depth_texture, gpu::ImageLayout::kUndefined);
    if (resources.background_texture)
        TransitionRenderImage(backend_, resources.background_texture, gpu::ImageLayout::kUndefined);
    SubmitRenderCommandsAndWait(backend_);
    if (secondary)
    {
        output.CompositeFrame(preserve_background, false);
        return;
    }
    exposure_frame_ = auto_exposure_task_.Resolve(&exposure_measurement_) ? int64_t(inputs.frame_index) : -1;
    bloom_frame_ = bloom_enabled_ ? int64_t(inputs.frame_index) : -1;
    previous_view_projection_matrix_ = current_view_projection_matrix_;
    previous_view_model_matrix_ = current_view_model_matrix_;
    has_previous_view_projection_ = true;
    scene_.grid_staging.reset();
    output.CompositeFrame(preserve_background, false);
}
