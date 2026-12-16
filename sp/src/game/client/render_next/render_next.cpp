#include "render_next.h"

#ifdef SOURCE_SDK_RENDER_NEXT

#include "core/render_scene.h"
#include "backend/gpu_scene_resources.h"
#include "backend/render_backend.h"
#include "source_adapter/source_adapter.h"
#include "source_adapter/materials/source_material_manager.h"
#include "source_adapter/materials/source_texture_manager.h"
#include "core/render_graph.h"
#include "tasks/sky_render_task.h"
#include "tasks/shadows/render_shadowmaps_task.h"
#include "tasks/raytracing/rt_task.h"
#include "tasks/draw_scene_task.h"
#include "tasks/postprocess/taa_task.h"
#include "tasks/postprocess/post_process_task.h"
#include "tasks/postprocess/auto_exposure_task.h"
#include "tasks/copy_depth_task.h"
#include "backend/dx9_interop.h"
#include "mathlib/vmatrix.h"
#include "convar.h"
#include "cdll_client_int.h"
#include "dlight.h"
#include "iefx.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "ivrenderview.h"
#include "view_shared.h"
#include "view.h"
#include "ienginevgui.h"
#include "vgui_controls/Button.h"
#include "vgui_controls/CheckButton.h"
#include "vgui_controls/Frame.h"

#include <array>
#include <cmath>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <vector>
#include "core/frame_timing.h"

ConVar r_dynamic_shadows("r_dynamic_shadows", "0", FCVAR_ARCHIVE,
    "RenderNext: dynamic sun and local shadows (r_dynamic_shadows_local). Sun mode: "
    "1 = cascaded shadow maps, 2 = ray traced with RadeonRays (experimental).",
    true, 0.0f, true, 2.0f);
static ConVar r_dynamic_shadows_local_debug("r_dynamic_shadows_local_debug", "0", 0,
    "Display the RGB fraction blocked by local shadows (black = unchanged).");
static ConVar r_dynamic_shadows_local("r_dynamic_shadows_local", "1", FCVAR_ARCHIVE,
    "Evaluate local BSP lights per pixel with static and dynamic shadow maps. Requires r_dynamic_shadows.");
static ConVar r_rendernext_rt_reflections("r_rendernext_rt_reflections", "0", FCVAR_ARCHIVE,
    "RenderNext: replace the cubemap reflections of opaque surfaces with mirror rays traced with RadeonRays, "
    "shaded with static lighting (experimental). 2 = show only the traced reflections (purple: cubemap kept).",
    true, 0.0f, true, 2.0f);
ConVar r_rendernext("r_rendernext", "1", 0,
    "Use RenderNext for the main view. Set to 0 to compare against the original Source renderer.");
static ConVar r_rendernext_hdr("r_rendernext_hdr", "0", FCVAR_ARCHIVE,
    "RenderNext: render into a linear 16-bit float target and encode it in a post-processing pass "
    "(the new post-processing pipeline). 0 = 8-bit sRGB scene target, as Source.", true, 0.0f, true, 1.0f);
float GetSourceBloomAmount(); // viewpostprocess.cpp

static ConVar r_rendernext_autoexposure("r_rendernext_autoexposure", "2", FCVAR_ARCHIVE,
    "RenderNext with r_rendernext_hdr 1 and mat_hdr_level 2: meter auto exposure on the HDR scene color. "
    "0 = Source's histogram of the 8-bit framebuffer, 1 = Source's algorithm on the HDR color, "
    "2 = modern: center-weighted log histogram, percentile window average, adaptation in EV.",
    true, 0.0f, true, 2.0f);
static ConVar r_rendernext_exposure_compensation("r_rendernext_exposure_compensation", "0", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: exposure compensation in EV (stops) over middle grey.");
static ConVar r_rendernext_exposure_speed_bright("r_rendernext_exposure_speed_bright", "3", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: adaptation rate (1/s) towards a brighter view (exposure going down).",
    true, 0.01f, false, 0.0f);
static ConVar r_rendernext_exposure_speed_dark("r_rendernext_exposure_speed_dark", "1", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: adaptation rate (1/s) towards a darker view (exposure going up).",
    true, 0.01f, false, 0.0f);
static ConVar r_rendernext_exposure_min("r_rendernext_exposure_min", "0", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: lowest exposure, in place of the map's env_tonemap_controller minimum. "
    "0 keeps the map's value. Physically scaled sunlight needs a wider range than Source's maps set.",
    true, 0.0f, false, 0.0f);
static ConVar r_rendernext_exposure_max("r_rendernext_exposure_max", "0", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: highest exposure, in place of the map's env_tonemap_controller maximum. "
    "0 keeps the map's value.", true, 0.0f, false, 0.0f);
static ConVar r_rendernext_exposure_dark_ev("r_rendernext_exposure_dark_ev", "-4", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: average scene log2 luminance below which views adapt only partly.");
static ConVar r_rendernext_exposure_dark_adaptation("r_rendernext_exposure_dark_adaptation", "0.5", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: fraction of the luminance drop below r_rendernext_exposure_dark_ev that is "
    "compensated, so dark places stay dark. 1 = full adaptation.", true, 0.0f, true, 1.0f);
static ConVar r_rendernext_exposure_debug("r_rendernext_exposure_debug", "0", 0,
    "RenderNext auto exposure: 1 = show the metering on screen, 2 = also print it to the console once a second.",
    true, 0.0f, true, 2.0f);
static ConVar r_rendernext_hitch_ms("r_rendernext_hitch_ms", "0", 0,
    "Report frames longer than this many milliseconds with the CPU time of each RenderNext section (0: off).");

namespace frame_timing
{
namespace
{
std::vector<std::pair<char const*, double>> g_sections;
double g_frame_start = 0;
}
bool Enabled() { return r_rendernext_hitch_ms.GetFloat() > 0; }
void Add(char const* section, double seconds)
{
    if (Enabled())
        g_sections.emplace_back(section, seconds);
}
Scope::Scope(char const* name) : section(name), start(Enabled() ? Plat_FloatTime() : 0) {}
Scope::~Scope()
{
    if (start > 0)
        Add(section, Plat_FloatTime() - start);
}

// Called at the start of each RenderNext view: reports the previous frame.
void BeginFrame()
{
    double now = Plat_FloatTime();
    float threshold = r_rendernext_hitch_ms.GetFloat();
    if (threshold > 0 && g_frame_start > 0 && (now - g_frame_start) * 1000 > threshold)
    {
        double inside = 0;
        std::string text;
        char buffer[96];
        for (auto const& [name, seconds] : g_sections)
        {
            if (seconds * 1000 < .5)
                continue;
            Q_snprintf(buffer, sizeof(buffer), " %s %.1f", name, seconds * 1000);
            text += buffer;
        }
        for (auto const& [name, seconds] : g_sections)
            if (name[0] == '#') inside += seconds;
        Msg("RenderNext hitch: frame %d, %.1f ms (RenderView %.1f ms):%s\n", gpGlobals->framecount,
            (now - g_frame_start) * 1000, inside * 1000, text.c_str());
    }
    g_sections.clear();
    g_frame_start = now;
}
}

static ConVar r_rendernext_taa("r_rendernext_taa", "1", FCVAR_ARCHIVE,
    "Enable RenderNext temporal anti-aliasing (sub-pixel projection jitter and history resolve).", true, 0.0f, true, 1.0f);
static ConVar r_rendernext_world_partition("r_rendernext_world_partition", "1", 0,
    "Restrict RenderNext views, local lights and shadow casters to the camera's connected BSP world.");
static ConVar r_rendernext_water_reflection("r_rendernext_water_reflection", "1", FCVAR_ARCHIVE,
    "Render the water reflection view with RenderNext instead of Source's DX9 scene redraw.");

namespace
{
class RenderNextVideoOptions final : public vgui::Frame
{
public:
    RenderNextVideoOptions() : Frame(nullptr, "RenderNextVideoOptions")
    {
        SetParent(enginevgui->GetPanel(PANEL_GAMEUIDLL));
        SetTitle("RenderNext Graphics", true);
        SetSize(370, 140);
        SetSizeable(false);
        SetDeleteSelfOnClose(true);

        shadowmaps_ = new vgui::CheckButton(this, "ShadowMaps", "Dynamic shadow maps");
        shadowmaps_->SetBounds(20, 42, 320, 24);
        shadowmaps_->SetSelected(r_dynamic_shadows.GetBool());

        auto* apply = new vgui::Button(this, "Apply", "Apply", this, "Apply");
        apply->SetBounds(180, 90, 78, 26);
        auto* close = new vgui::Button(this, "Close", "Close", this, "Close");
        close->SetBounds(270, 90, 78, 26);
    }

    void OnCommand(char const* command) override
    {
        if (!Q_stricmp(command, "Apply"))
        {
            // Keep the ray traced mode when it is already selected.
            if (shadowmaps_->IsSelected() != r_dynamic_shadows.GetBool())
                r_dynamic_shadows.SetValue(shadowmaps_->IsSelected());
            return;
        }
        Frame::OnCommand(command);
    }

private:
    vgui::CheckButton* shadowmaps_;
};
}

CON_COMMAND_F(rendernext_video_options, "Open the RenderNext graphics settings.", FCVAR_CLIENTDLL | FCVAR_CLIENTCMD_CAN_EXECUTE)
{
    static vgui::DHANDLE<RenderNextVideoOptions> dialog;
    if (!dialog.Get())
        dialog = new RenderNextVideoOptions();
    dialog->MoveToCenterOfScreen();
    dialog->DoModal();
}

class RenderImpl : public RenderNext
{
public:
    void Init() override;
    void Shutdown() override;
    void LoadLevel(char const* level_name) override;
    void UnloadLevel() override;
    bool RenderView(CViewSetup const& view_setup, float fog_max_density, bool flashlight_on, bool preserve_background, CClientRenderablesList const* renderables) override;
    bool RenderReflection(CViewSetup const& view_setup, float clip_z, float fog_max_density,
        CClientRenderablesList const* renderables) override;
    AutoExposure UpdateAutoExposure(float min_exposure, float max_exposure, float current_exposure,
        float* value) override;
    bool DrawsBloom() const override { return bloom_frame_ == gpGlobals->framecount; }
    bool OwnsFlashlight() const override;
    void SetFlashlight(RenderNextFlashlight const& flashlight) override
    {
        flashlight_ = flashlight;
        flashlight_frame_ = gpGlobals->framecount;
    }

    bool DrawsEntity(IClientRenderable const* renderable) const override
    {
        return engine_adapter_.DrawsEntity(renderable);
    }
    void ReloadPipelines() override;
    void PresentDebugView() override;

private:
    void Initialize();
    void ClearSharedTargets(RenderBackendResources& resources);
    void BuildScene(char const* level_name);
    void SyncSceneToGpu();
    void UploadSkyboxTextures();
    void RefreshShadowmaps();
    void UpdateDrawBindings();
    void UpdateLightStyles();
    void UpdateDynamicLights(WorldPartition::Id world);
    // secondary: a view besides the main one (the water reflection). It reuses this frame's
    // shadow maps and leaves the main view's TAA, velocity and exposure state alone.
    void PrepareFrame(CViewSetup const& view_setup, float fog_max_density, RenderBackendResources& resources,
        float clip_z, bool secondary);
    void DrawScene(bool preserve_background, RenderBackendResources& resources, bool secondary);
    void FinalizeFrame(bool preserve_background, RenderBackendResources& resources, bool secondary);
    void UpdateRenderableEntities(CClientRenderablesList const* renderables);

private:
    SourceAdapter engine_adapter_;
    RenderBackendContext backend_;
    RenderBackendResources backend_resources_;
    RenderGraph render_graph_;
    // The water reflection view: its own targets, sharing the camera buffers.
    RenderBackendResources reflection_resources_;
    RenderGraph reflection_graph_;
    SkyRenderTask sky_render_task_;
    RenderShadowmapsTask render_shadowmaps_task_;
    RayTracingTask ray_tracing_task_;
    DrawSceneTask draw_opaque_scene_task_;
    DrawSceneTask draw_translucent_scene_task_;
    TaaTask taa_task_;
    PostProcessTask post_process_task_;
    AutoExposureTask auto_exposure_task_;
    CopyDepthTask copy_depth_task_;
    RenderScene scene_;
    SourceTextureManager texture_manager_;
    SourceMaterialManager material_manager_;
    uint32_t bound_texture_count_ = 0;
    std::array<float, LightmapAtlas::kStyleCount> light_style_values_ = {};
    gpu::BufferPtr light_style_staging_buffer_;
    gpu::BufferPtr dynamic_light_staging_buffer_;
    uint32_t dynamic_light_count_ = 0;
    // The player's flashlight, published each frame by CFlashlightEffect while it is on.
    RenderNextFlashlight flashlight_ = {};
    int flashlight_frame_ = -1000;
    bool flashlight_active_ = false;
    uint32_t flashlight_texture_ = 0;
    int composited_frame_ = -1000;
    uint32_t viewport_width_ = 0;
    uint32_t viewport_height_ = 0;
    bool initialized_ = false;
    bool ready_ = false;
    // Between UnloadLevel and LoadLevel there is no scene to draw.
    bool level_loaded_ = false;
    bool release_callback_registered_ = false;
    bool shadowmaps_enabled_ = false;
    bool shadow_warning_ = false;
    bool rt_sun_shadows_ = false;
    bool rt_reflections_ = false;
    int debug_view_ = 0;
    int debug_frame_ = -1;
    bool taa_enabled_ = false;
    bool hdr_ = false;
    uint32_t auto_exposure_ = 0;
    float frame_exposure_ = 1.0f;
    float view_output_scale_ = 1.0f;
    int exposure_frame_ = -1;
    AutoExposureTask::Measurement exposure_measurement_;
    double exposure_print_time_ = 0.0;
    double exposure_update_time_ = 0.0;
    int exposure_adapted_frame_ = -1;
    bool bloom_enabled_ = false;
    int bloom_frame_ = -1;
    float adapted_exposure_ = 1.0f;
    Vector2D tan_half_fov_;
    Vector camera_origin_;
    Vector camera_forward_;
    Vector camera_right_;
    Vector camera_up_;
    VMatrix previous_view_projection_matrix_ = {};
    VMatrix current_view_projection_matrix_ = {};
    VMatrix clip_reprojection_matrix_ = {};
    Vector2D jitter_ndc_ = Vector2D(0.0f, 0.0f);
    uint32_t jitter_frame_index_ = 0;
    bool has_previous_view_projection_ = false;
};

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

void RenderImpl::Init()
{
    if (!initialized_)
    {
        initialized_ = true;
        try
        {
            Initialize();
            ready_ = true;
        }
        catch (std::exception const& error)
        {
            ReleaseDX9Interop();
            Warning("RenderNext initialization failed: %s\n", error.what());
        }
    }

    if (ready_ && !release_callback_registered_)
    {
        materials->AddReleaseFunc(ReleaseDX9Interop);
        release_callback_registered_ = true;
    }
}

void RenderImpl::Shutdown()
{
    ready_ = false;
    if (release_callback_registered_)
    {
        materials->RemoveReleaseFunc(ReleaseDX9Interop);
        release_callback_registered_ = false;
    }
    backend_.cmd_buffer.reset();
    if (backend_.device)
        backend_.device->WaitIdle();
    ClearSharedTargets(backend_resources_);
    ClearSharedTargets(reflection_resources_);
    ReleaseDX9Interop();
}

void RenderImpl::Initialize()
{
    InitializeRenderBackend(__FILE__, backend_, backend_resources_);
    EnsureRenderCommandBuffer(backend_);
    texture_manager_.LoadTexture(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, "");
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
    UpdateLightStyles();
    UpdateDynamicLights(scene_.active_world);
    sky_render_task_.Initialize(backend_.device, backend_resources_, scene_, texture_manager_);
    render_shadowmaps_task_.Initialize(backend_.device, scene_, texture_manager_);
    ray_tracing_task_.Initialize(backend_.device);
    draw_opaque_scene_task_.Initialize(backend_.device, backend_resources_.camera_buffer, scene_, DrawSceneTask::PassType::kOpaque);
    draw_translucent_scene_task_.Initialize(backend_.device, backend_resources_.camera_buffer, scene_, DrawSceneTask::PassType::kTranslucent);
    taa_task_.Initialize(backend_.device);
    post_process_task_.Initialize(backend_.device);
    auto_exposure_task_.Initialize(backend_.device);
    copy_depth_task_.Initialize(backend_.device);
    UploadSkyboxTextures();
    SubmitRenderCommandsAndWait(backend_);
    draw_opaque_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, texture_manager_);
    draw_translucent_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, texture_manager_);
    render_shadowmaps_task_.UpdateSceneBindings(scene_, texture_manager_);
    sky_render_task_.UpdateBindings(backend_resources_, scene_, texture_manager_);
    bound_texture_count_ = texture_manager_.GetTextureCount();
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

    reflection_resources_.camera_buffer = backend_resources_.camera_buffer;
    reflection_resources_.camera_staging_buffer = backend_resources_.camera_staging_buffer;
    reflection_resources_.inverse_view_proj_buffer = backend_resources_.inverse_view_proj_buffer;
    reflection_resources_.inverse_view_proj_staging_buffer = backend_resources_.inverse_view_proj_staging_buffer;
    reflection_graph_.Reset();
    reflection_graph_.AddTask(sky_render_task_);
    reflection_graph_.AddTask(draw_opaque_scene_task_);
    reflection_graph_.AddTask(draw_translucent_scene_task_);
    reflection_graph_.AddTask(taa_task_);
    reflection_graph_.AddTask(post_process_task_);
    reflection_graph_.AddTask(copy_depth_task_);
}

// RenderNext lights the world and its models with the flashlight while this
// view composites; Source's own passes then reach only what it still draws.
bool RenderImpl::OwnsFlashlight() const
{
    return ready_ && r_rendernext.GetBool() && gpGlobals->framecount - composited_frame_ <= 2;
}

void RenderImpl::UnloadLevel()
{
    if (!ready_)
        return;

    // Nothing recorded may reference the resources released below.
    if (backend_.cmd_buffer)
        SubmitRenderCommandsAndWait(backend_);
    backend_.graphics_queue->WaitIdle();
    backend_resources_.scene_color_texture.reset();
    backend_resources_.velocity_texture.reset();
    backend_resources_.depth_texture.reset();
    reflection_resources_.scene_color_texture.reset();
    reflection_resources_.hdr_color_texture.reset();
    reflection_resources_.velocity_texture.reset();
    reflection_resources_.depth_texture.reset();
    taa_task_.ResetHistory(backend_);
    backend_.image_layouts.clear();
    texture_manager_.Reset();
    material_manager_.Reset();
    ray_tracing_task_.Reset();
    engine_adapter_.UnloadWorld();
    // Reset() keeps the vectors' capacity. Replace the scene to return its memory.
    scene_ = RenderScene{};
    bound_texture_count_ = 0;
    has_previous_view_projection_ = false;
    level_loaded_ = false;
}

void RenderImpl::LoadLevel(char const* level_name)
{
    if (!ready_)
        return;

    BuildScene(level_name);
    EnsureRenderCommandBuffer(backend_);
    SyncSceneToGpu();
    level_loaded_ = true;
}

bool RenderImpl::RenderView(CViewSetup const& view_setup, float fog_max_density, bool flashlight_on, bool preserve_background, CClientRenderablesList const* renderables)
{
    if (!ready_ || !level_loaded_)
        return false;

    (void)flashlight_on; // RenderNext lights the flashlight itself (OwnsFlashlight).
    if (!r_rendernext.GetBool())
    {
        if (has_previous_view_projection_)
        {
            taa_task_.ResetHistory(backend_);
            has_previous_view_projection_ = false;
        }
        return false;
    }

    frame_timing::BeginFrame();
    frame_timing::Scope frame_scope("#RenderView");
    try
    {
        // HDR: the native 3D skybox becomes part of the scene color, so exposure, TAA and the
        // post-processing see the whole view.
        hdr_ = r_rendernext_hdr.GetBool();
        if (!PrepareDX9Frame(*backend_.device, backend_resources_.color_texture, backend_resources_.shared_depth_texture,
            hdr_ && preserve_background ? &backend_resources_.background_texture : nullptr))
        {
            has_previous_view_projection_ = false;
            taa_task_.ResetHistory(backend_);
            return false;
        }

        if (ResizeRenderTargets(backend_, backend_resources_, backend_resources_.color_texture->GetWidth(),
            backend_resources_.color_texture->GetHeight(), hdr_))
        {
            has_previous_view_projection_ = false;
            taa_task_.ResetHistory(backend_);
        }

        if (RefreshLightmapAtlas(scene_.lightmap_atlas, scene_.no_sun_texture != nullptr))
        {
            EnsureRenderCommandBuffer(backend_);
            UploadLightmapPair(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_);
            UpdateDrawBindings();
            taa_task_.ResetHistory(backend_);
            has_previous_view_projection_ = false;
        }
        WorldPartition::Id const world = r_rendernext_world_partition.GetBool()
            ? scene_.partition.AtPoint(view_setup.origin.Base()) : 0;
        if (world != scene_.active_world)
        {
            scene_.active_world = world;
            taa_task_.ResetHistory(backend_);
            has_previous_view_projection_ = false;
        }
        bool first_frame = !has_previous_view_projection_;
        { frame_timing::Scope t("RefreshShadowmaps"); RefreshShadowmaps(); }
        UpdateLightStyles();
        UpdateDynamicLights(world);
        flashlight_active_ = gpGlobals->framecount - flashlight_frame_ <= 1;
        if (flashlight_active_)
        {
            EnsureRenderCommandBuffer(backend_);
            flashlight_texture_ = texture_manager_.LoadTexture(backend_.device, *backend_.cmd_buffer,
                backend_.image_layouts, flashlight_.texture, SourceTextureManager::Usage::kSrgb);
            if (flashlight_.shadows && EnsureFlashlightShadowmap(backend_.device, scene_))
                UpdateDrawBindings();
        }
        { frame_timing::Scope t("Entities"); UpdateRenderableEntities(renderables); }
        rt_sun_shadows_ = shadowmaps_enabled_ && r_dynamic_shadows.GetInt() == 2 && ray_tracing_task_.IsAvailable();
        rt_reflections_ = r_rendernext_rt_reflections.GetBool() && ray_tracing_task_.IsAvailable();
        static ConVarRef debug("r_rendernext_rt_reflections_debug");
        int const view = scene_.local_atlas && r_dynamic_shadows_local_debug.GetBool() ? 10 : !rt_reflections_ ? 0 : debug.GetInt() ? debug.GetInt() + 1
            : r_rendernext_rt_reflections.GetInt() == 2 ? 1 : 0;
        if (view != debug_view_)
            taa_task_.ResetHistory(backend_);
        debug_view_ = view;
        taa_enabled_ = r_rendernext_taa.GetBool() && !debug_view_;
        static ConVarRef mat_dynamic_tonemapping("mat_dynamic_tonemapping");
        static ConVarRef r_rendernext_bloom("r_rendernext_bloom");
        bloom_enabled_ = hdr_ && !debug_view_ && r_rendernext_bloom.GetBool();
        auto_exposure_ = hdr_ && !debug_view_
            && mat_dynamic_tonemapping.IsValid() && mat_dynamic_tonemapping.GetBool()
            && g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER
            ? static_cast<uint32_t>(r_rendernext_autoexposure.GetInt()) : 0u;
        { frame_timing::Scope t("PrepareFrame"); PrepareFrame(view_setup, fog_max_density, backend_resources_, -FLT_MAX, false); }
        DrawScene(preserve_background, backend_resources_, false);
        { frame_timing::Scope t("Finalize+GPU wait"); FinalizeFrame(preserve_background, backend_resources_, false); }
        debug_frame_ = debug_view_ ? gpGlobals->framecount : -1;
        composited_frame_ = gpGlobals->framecount;
        ClearSharedTargets(backend_resources_);
        if (first_frame)
            DevMsg("RenderNext: composited the first frame into Source.\n");
        return true;
    }
    catch (std::exception const& error)
    {
        Warning("RenderNext frame failed, restoring Source rendering: %s\n", error.what());
        ready_ = false;
        backend_.cmd_buffer.reset();
        ClearSharedTargets(backend_resources_);
        return false;
    }
}

// Source's water reflection view (CAboveWaterView::CReflectionView), drawn before the main view
// into the reflection render target it has bound. It reuses the shadow maps and bindings of the
// main view, which keeps rendering them every frame.
bool RenderImpl::RenderReflection(CViewSetup const& view_setup, float clip_z, float fog_max_density,
    CClientRenderablesList const* renderables)
{
    if (!ready_ || !level_loaded_ || !r_rendernext.GetBool() || !r_rendernext_water_reflection.GetBool())
        return false;
    // Wait for the main view to set up the frame state the reflection reuses.
    if (gpGlobals->framecount - composited_frame_ > 2)
        return false;

    frame_timing::Scope frame_scope("Reflection");
    try
    {
        if (!PrepareDX9Frame(*backend_.device, reflection_resources_.color_texture,
            reflection_resources_.shared_depth_texture, nullptr))
            return false;
        ResizeRenderTargets(backend_, reflection_resources_, reflection_resources_.color_texture->GetWidth(),
            reflection_resources_.color_texture->GetHeight(), hdr_);
        UpdateLightStyles();
        // The mirrored eye can be in solid, or inside another world below the water.
        // This pass runs before the main view, including on the frame of a teleport.
        WorldPartition::Id const world = r_rendernext_world_partition.GetBool()
            ? scene_.partition.AtPoint(MainViewOrigin().Base()) : 0;
        UpdateDynamicLights(world);
        scene_.track_motion = false;
        { frame_timing::Scope t("ReflEntities"); UpdateRenderableEntities(renderables); }
        scene_.track_motion = true;
        { frame_timing::Scope t("ReflPrepare"); PrepareFrame(view_setup, fog_max_density, reflection_resources_, clip_z, true); }
        auto const previous_world = scene_.active_world;
        scene_.active_world = world;
        DrawScene(false, reflection_resources_, true);
        scene_.active_world = previous_world;
        { frame_timing::Scope t("ReflSubmit+wait"); FinalizeFrame(false, reflection_resources_, true); }
        ClearSharedTargets(reflection_resources_);
        return true;
    }
    catch (std::exception const& error)
    {
        scene_.track_motion = true;
        Warning("RenderNext reflection failed, restoring Source rendering: %s\n", error.what());
        ready_ = false;
        backend_.cmd_buffer.reset();
        ClearSharedTargets(reflection_resources_);
        return false;
    }
}

// Source still renders native entities, bloom and color correction after the world.
// Show diagnostic values unmodified after those passes, before the HUD.
void RenderImpl::PresentDebugView()
{
    if (!ready_ || debug_frame_ != gpGlobals->framecount)
        return;
    debug_frame_ = -1;
    CMatRenderContextPtr context(materials);
    if (context->GetCallQueue())
        return;
    context->Flush();
    try
    {
        CompositeDX9Frame(false, true);
    }
    catch (std::exception const& error)
    {
        Warning("RenderNext diagnostic composite failed: %s\n", error.what());
    }
}

RenderNext::AutoExposure RenderImpl::UpdateAutoExposure(float min_exposure, float max_exposure,
    float current_exposure, float* value)
{
    if (exposure_frame_ != gpGlobals->framecount)
        return AutoExposure::kNone;
    if (exposure_measurement_.mode == 1)
    {
        *value = exposure_measurement_.target_ratio;
        return AutoExposure::kTargetRatio;
    }
    // Source can post-process more than once a frame: adapt once and repeat the result.
    if (exposure_adapted_frame_ == exposure_frame_)
    {
        *value = adapted_exposure_;
        return AutoExposure::kExposure;
    }
    exposure_adapted_frame_ = exposure_frame_;

    // Exposure compensation curve: below the dark threshold the view adapts only partly.
    float scene_ev = exposure_measurement_.average_ev;
    float const dark_ev = r_rendernext_exposure_dark_ev.GetFloat();
    if (scene_ev < dark_ev)
        scene_ev = dark_ev + (scene_ev - dark_ev) * r_rendernext_exposure_dark_adaptation.GetFloat();

    // Map the metered average to middle grey, within the map's (env_tonemap_controller) range.
    if (r_rendernext_exposure_min.GetFloat() > 0.0f)
        min_exposure = r_rendernext_exposure_min.GetFloat();
    if (r_rendernext_exposure_max.GetFloat() > 0.0f)
        max_exposure = r_rendernext_exposure_max.GetFloat();
    float const middle_grey_ev = std::log2(0.18f);
    float target_ev = middle_grey_ev + r_rendernext_exposure_compensation.GetFloat() - scene_ev;
    target_ev = (std::max)(std::log2((std::max)(min_exposure, 1e-3f)),
        (std::min)(std::log2((std::max)(max_exposure, 1e-3f)), target_ev));

    // Frame-rate independent exponential adaptation in EV, faster towards bright views. The material
    // system drifts slightly from the scale set on it, so adapt from the last result and follow
    // Source's scale only when it was reset (level load, spawn) or forced.
    if (!(adapted_exposure_ > 0.0f) || std::fabs(std::log2((std::max)(current_exposure, 1e-3f) / adapted_exposure_)) > 0.25f)
        adapted_exposure_ = (std::max)(current_exposure, 1e-3f);
    float const current_ev = std::log2(adapted_exposure_);
    float const rate = target_ev < current_ev ? r_rendernext_exposure_speed_bright.GetFloat()
        : r_rendernext_exposure_speed_dark.GetFloat();
    // Real time between updates; the first update after a pause adapts by at most a quarter second.
    double const now = Plat_FloatTime();
    float const dt = exposure_update_time_ > 0.0 ? static_cast<float>((std::min)(now - exposure_update_time_, 0.25)) : 0.0f;
    exposure_update_time_ = now;
    float const exposure_ev = current_ev + (target_ev - current_ev) * (1.0f - std::exp(-dt * rate));
    *value = std::exp2(exposure_ev);
    adapted_exposure_ = *value;

    int const debug = r_rendernext_exposure_debug.GetInt();
    if (debug != 0)
    {
        engine->Con_NPrintf(20, "RenderNext exposure: scene %.2f EV (compensated %.2f), target %.3f, exposure %.3f, "
            "range %.2f - %.2f", exposure_measurement_.average_ev, scene_ev, std::exp2(target_ev), *value,
            min_exposure, max_exposure);
        if (debug == 2 && now >= exposure_print_time_)
        {
            exposure_print_time_ = now + 1.0;
            Msg("RenderNext exposure: scene %.2f EV, target %.3f, exposure %.3f -> %.3f (dt %.4f), range %.2f - %.2f\n",
                exposure_measurement_.average_ev, std::exp2(target_ev), current_exposure, *value, dt,
                min_exposure, max_exposure);
        }
    }
    return AutoExposure::kExposure;
}

void RenderImpl::ClearSharedTargets(RenderBackendResources& resources)
{
    backend_.image_layouts.erase(resources.color_texture.get());
    backend_.image_layouts.erase(resources.shared_depth_texture.get());
    backend_.image_layouts.erase(resources.background_texture.get());
    resources.color_texture.reset();
    resources.shared_depth_texture.reset();
    resources.background_texture.reset();
}

void RenderImpl::ReloadPipelines()
{
    if (!backend_.device)
    {
        Warning("reloadpipelines: render backend is not initialized\n");
        return;
    }

    gpu::PipelineReloadResult result = backend_.device->ReloadPipelines();
    scene_.local_static_depth = {};
    UpdateDrawBindings();

    if (result.success)
    {
        ConMsg("reloadpipelines: reloaded %u pipeline(s)\n", result.reloaded_count);
    }
    else
    {
        Warning("reloadpipelines: reloaded %u pipeline(s) with errors:\n%s\n", result.reloaded_count, result.error.c_str());
    }
}

void RenderImpl::BuildScene(char const* level_name)
{
    EnsureRenderCommandBuffer(backend_);
    backend_resources_.scene_color_texture.reset();
    backend_resources_.velocity_texture.reset();
    backend_resources_.depth_texture.reset();
    reflection_resources_.scene_color_texture.reset();
    reflection_resources_.hdr_color_texture.reset();
    reflection_resources_.velocity_texture.reset();
    reflection_resources_.depth_texture.reset();
    taa_task_.ResetHistory(backend_);
    backend_.image_layouts.clear();
    texture_manager_.Reset();
    material_manager_.Reset();
    ray_tracing_task_.Reset();
    scene_.Reset();
    bound_texture_count_ = 0;
    engine_adapter_.BuildWorldScene(level_name, scene_, backend_.device, *backend_.cmd_buffer, backend_.image_layouts,
        texture_manager_, material_manager_);
    has_previous_view_projection_ = false;
}

void RenderImpl::SyncSceneToGpu()
{
    EnsureRenderCommandBuffer(backend_);
    SyncRenderSceneToGpu(backend_.device, *backend_.cmd_buffer, backend_.image_layouts,
        scene_, texture_manager_, material_manager_);
    UpdateLightStyles();
    UpdateDynamicLights(scene_.active_world);
    shadow_warning_ = false;
    shadowmaps_enabled_ = r_dynamic_shadows.GetBool() && scene_.no_sun_texture && scene_.lights.Size() == 1;
    ConfigureShadowmaps(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_, shadowmaps_enabled_,
        r_dynamic_shadows.GetBool() && r_dynamic_shadows_local.GetBool() && scene_.has_light_grid);
    if (shadowmaps_enabled_)
        Msg("RenderNext CSM: .nosun near, .rt far, %u cascades at %u x %u.\n",
            RenderScene::kMaxShadowmaps, RenderScene::kShadowmapResolution, RenderScene::kShadowmapResolution);
    UploadSkyboxTextures();
    UpdateDrawBindings();
    sky_render_task_.UpdateBindings(backend_resources_, scene_, texture_manager_);
    bound_texture_count_ = texture_manager_.GetTextureCount();
    SubmitRenderCommandsAndWait(backend_);
}

void RenderImpl::UploadSkyboxTextures()
{
    std::array<SkyFaceSource, 6> skybox_texture_names;
    engine_adapter_.GetSkyboxFaces(skybox_texture_names);
    UploadSkyboxTexturesToGpu(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, skybox_texture_names, texture_manager_, scene_);
}

void RenderImpl::RefreshShadowmaps()
{
    bool requested = r_dynamic_shadows.GetBool();
    bool enabled = requested && scene_.no_sun_texture && scene_.lights.Size() == 1;
    bool local = requested && r_dynamic_shadows_local.GetBool() && scene_.has_light_grid;
    if (requested && !enabled && !local && !shadow_warning_)
        Warning("RenderNext: no usable dynamic lighting layers. Keeping baked light.\n");
    shadow_warning_ = requested && !enabled && !local;
    if (enabled == shadowmaps_enabled_ && local == bool(scene_.local_atlas))
        return;

    EnsureRenderCommandBuffer(backend_);
    ConfigureShadowmaps(backend_.device, *backend_.cmd_buffer, backend_.image_layouts, scene_, enabled, local);
    shadowmaps_enabled_ = enabled;
    UpdateDrawBindings();
    taa_task_.ResetHistory(backend_);
    Msg("RenderNext shadows: sun %s, local %s.\n", enabled ? "on" : "off", local ? "on" : "off");
}

void RenderImpl::UpdateDrawBindings()
{
    draw_opaque_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, texture_manager_);
    draw_translucent_scene_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, texture_manager_);
    if (shadowmaps_enabled_ || scene_.local_atlas)
        render_shadowmaps_task_.UpdateSceneBindings(scene_, texture_manager_);
    ray_tracing_task_.UpdateSceneBindings(backend_resources_.camera_buffer, scene_, texture_manager_);
}

void RenderImpl::UpdateLightStyles()
{
    std::array<float, LightmapAtlas::kStyleCount> values = {};
    for (uint32_t i = 0; i < values.size(); ++i)
    {
        if (scene_.lightmap_atlas.styles.test(i))
            values[i] = engine->LightStyleValue(i);
    }

    if (scene_.light_styles && values == light_style_values_)
        return;

    if (!scene_.light_styles)
    {
        scene_.light_styles = backend_.device->CreateBuffer(sizeof(values), sizeof(float), gpu::BufferFlags::kShaderResource);
    }
    EnsureRenderCommandBuffer(backend_);
    UploadBufferData(backend_.device, *backend_.cmd_buffer, light_style_staging_buffer_, scene_.light_styles,
        values.data(), sizeof(values));
    light_style_values_ = values;
}

void RenderImpl::UpdateDynamicLights(WorldPartition::Id world)
{
    std::array<RuntimeLight, MAX_DLIGHTS> lights;
    if (!scene_.runtime_lights)
        scene_.runtime_lights = backend_.device->CreateBuffer(sizeof(lights), sizeof(RuntimeLight), gpu::BufferFlags::kShaderResource);

    dynamic_light_count_ = 0;
    if (!effects)
        return;

    dlight_t* active[MAX_DLIGHTS];
    int count = effects->CL_GetActiveDLights(active);
    for (int i = 0; i < count; ++i)
    {
        dlight_t const& source = *active[i];
        if (source.radius <= 0.0f || (source.flags & DLIGHT_DISPLACEMENT_MASK))
            continue;

        if (world && !WorldPartition::Matches(world, scene_.partition.AtPoint(source.origin.Base())))
            continue;

        float intensity = source.style >= 0 && source.style < LightmapAtlas::kStyleCount
            ? engine->LightStyleValue(source.style) : 1.0f;
        if (intensity <= 0.0f)
            continue;

        RuntimeLight& light = lights[dynamic_light_count_++];
        source.origin.CopyToArray(light.position);
        light.radius = source.radius;
        light.min_light = (std::max)(scene_.min_world_light, source.minlight);
        light.color[0] = intensity * TexLightToLinear(source.color.r, source.color.exponent);
        light.color[1] = intensity * TexLightToLinear(source.color.g, source.color.exponent);
        light.color[2] = intensity * TexLightToLinear(source.color.b, source.color.exponent);
        light.flags = source.flags;
        source.m_Direction.CopyToArray(light.direction);
        light.outer_cos = source.m_OuterAngle > 0.0f ? cosf(DEG2RAD(source.m_OuterAngle)) : -1.0f;
        light.inner_cos = source.m_InnerAngle > 0.0f ? cosf(DEG2RAD(source.m_InnerAngle)) : 1.0f;
    }

    if (dynamic_light_count_ > 0)
    {
        EnsureRenderCommandBuffer(backend_);
        UploadBufferData(backend_.device, *backend_.cmd_buffer, dynamic_light_staging_buffer_, scene_.runtime_lights,
            lights.data(), dynamic_light_count_ * sizeof(RuntimeLight));
    }
}

void RenderImpl::PrepareFrame(CViewSetup const& view_setup, float fog_max_density, RenderBackendResources& resources,
    float clip_z, bool secondary)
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
    };
    static_assert(sizeof(CameraFrameData) == 368 && sizeof(CameraFrameData) <= 512, "CameraCB layout and render_backend.cpp camera_size");

    viewport_width_ = resources.color_texture->GetWidth();
    viewport_height_ = resources.color_texture->GetHeight();
    EnsureRenderCommandBuffer(backend_);
    backend_.cmd_buffer->SetViewport(gpu::Viewport{0.0f, 0.0f, static_cast<float>(viewport_width_),
        static_cast<float>(viewport_height_), 0.0f, 1.0f});
    backend_.cmd_buffer->SetScissor(gpu::Rect{0, 0, static_cast<int32_t>(viewport_width_), static_cast<int32_t>(viewport_height_)});

    // Source continues drawing into this depth buffer using its own camera.
    // Keep DX12 on the same projection and sample grid for the shared view.
    VMatrix view_matrix, projection_matrix, view_projection_matrix, world_to_pixels;
    render->GetMatricesForView(view_setup, &view_matrix, &projection_matrix, &view_projection_matrix, &world_to_pixels);
    tan_half_fov_.Init(1.f / Max(fabsf(projection_matrix[0][0]), .01f),
        1.f / Max(fabsf(projection_matrix[1][1]), .01f));
    camera_origin_ = view_setup.origin;
    AngleVectors(view_setup.angles, &camera_forward_, &camera_right_, &camera_up_);

    VMatrix inverse_view_projection_matrix;
    MatrixInverseGeneral(view_projection_matrix, inverse_view_projection_matrix);
    MatrixTranspose(inverse_view_projection_matrix, inverse_view_projection_matrix);
    VMatrix current_view_projection;
    MatrixTranspose(view_projection_matrix, current_view_projection);
    // The main view's matrix becomes the previous one of the next frame.
    if (!secondary)
        current_view_projection_matrix_ = current_view_projection;

    // TAA: offset the rasterized positions by a sub-pixel Halton sample. Velocity and every
    // matrix shared with Source stay unjittered; the depth copy removes the offset again.
    jitter_ndc_.Init(0.0f, 0.0f);
    if (taa_enabled_ && !secondary)
    {
        uint32_t sample_index = jitter_frame_index_++ % 8u + 1u;
        jitter_ndc_.x = (ComputeHalton(sample_index, 2) - 0.5f) * 2.0f / static_cast<float>(Max(viewport_width_, 1u));
        jitter_ndc_.y = (ComputeHalton(sample_index, 3) - 0.5f) * -2.0f / static_cast<float>(Max(viewport_height_, 1u));
    }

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
    static ConVarRef r_rendernext_rt_reflections_debug("r_rendernext_rt_reflections_debug");
    camera_frame_data.rt_reflections = !rt_reflections_ || secondary ? 0u
        : r_rendernext_rt_reflections_debug.GetInt() != 0 ? 3u
        : static_cast<uint32_t>(r_rendernext_rt_reflections.GetInt());
    camera_frame_data.hdr_output = hdr_ ? 1u : 0u;
    camera_frame_data.local_flags = scene_.local_atlas && !secondary ? scene_.lightmap_atlas.world_light_count : 0;
    if (debug_view_ == 10 && !secondary) camera_frame_data.local_flags |= 65536u;
    camera_frame_data.clip_z = clip_z;
    if (flashlight_active_)
    {
        VMatrix world_to_texture;
        std::memcpy(world_to_texture.Base(), flashlight_.world_to_texture, sizeof(flashlight_.world_to_texture));
        MatrixTranspose(world_to_texture, camera_frame_data.flashlight_matrix);
        camera_frame_data.flashlight_origin.Init(flashlight_.origin[0], flashlight_.origin[1], flashlight_.origin[2]);
        bool const shadows = flashlight_.shadows && scene_.flashlight_depth;
        camera_frame_data.flashlight_flags = 1u | (shadows ? 2u : 0u);
        for (int i = 0; i < 3; ++i)
            camera_frame_data.flashlight_attenuation[i] = flashlight_.attenuation[i];
        camera_frame_data.flashlight_attenuation[3] = flashlight_.far_z;
        camera_frame_data.flashlight_color.Init(flashlight_.color[0], flashlight_.color[1], flashlight_.color[2]);
        camera_frame_data.flashlight_texture = flashlight_texture_;
        camera_frame_data.flashlight_shadow_atten = flashlight_.shadow_atten;
        camera_frame_data.flashlight_filter = flashlight_.shadow_filter;
        camera_frame_data.flashlight_slot = scene_.flashlight_slot;
    }
    CMatRenderContextPtr render_context(materials);
    camera_frame_data.fog_mode = render_context->GetFogMode();
    render_context->GetFogDistances(&camera_frame_data.fog_start, &camera_frame_data.fog_end, &camera_frame_data.fog_z);
    unsigned char fog_color[3] = {};
    render_context->GetFogColor(fog_color);
    for (int i = 0; i < 3; ++i)
        camera_frame_data.fog_color[i] = fog_color[i] / 255.0f;
    camera_frame_data.camera_origin = camera_origin_;
    camera_frame_data.fog_max_density = fog_max_density;
    // DX9 range fog uses the clip-space z of the D3D projection: (depth - near) * far / (far - near).
    camera_frame_data.camera_forward = camera_forward_;
    float const z_near = view_setup.zNear;
    float const z_far = (std::max)(view_setup.zFar, z_near + 1.0f);
    camera_frame_data.fog_depth_scale = z_far / (z_far - z_near);
    camera_frame_data.fog_depth_bias = -z_near * camera_frame_data.fog_depth_scale;
    camera_frame_data.dynamic_light_count = dynamic_light_count_;
    camera_frame_data.directional_light_count = scene_.lights.Size();
    static ConVarRef alpha_coverage("mat_alphacoverage", true);
    scene_.coverage_samples = alpha_coverage.IsValid() && alpha_coverage.GetBool()
        ? (std::max)(1, materials->GetCurrentConfigForVideoCard().m_nAASamples) : 1;
    camera_frame_data.coverage_samples = scene_.coverage_samples;
    camera_frame_data.jitter_ndc = secondary ? Vector2D(0.0f, 0.0f) : jitter_ndc_;
    static ConVarRef mat_fullbright("mat_fullbright", true);
    camera_frame_data.fullbright = mat_fullbright.IsValid() ? static_cast<uint32_t>(mat_fullbright.GetInt()) : 0u;
    camera_frame_data.linear_tone_scale = 1.0f;
    if (g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER)
    {
        // Source applies this exposure to linear lighting before writing the 8-bit framebuffer.
        camera_frame_data.linear_tone_scale = render_context->GetToneMappingScaleLinear().x;
    }

    // Source renders the water reflection at 1/4 of the exposure (SetLightmapScaleForWater in
    // viewrender.cpp). The render context still reports the unscaled value, so apply it here. The
    // HDR path tone maps at the full exposure and scales the result, so the curve sees the same
    // values as in the main view.
    view_output_scale_ = 1.0f;
    if (secondary && g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER)
    {
        if (hdr_)
            view_output_scale_ = 0.25f;
        else
            camera_frame_data.linear_tone_scale *= 0.25f;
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

void RenderImpl::DrawScene(bool preserve_background, RenderBackendResources& resources, bool secondary)
{
    RenderTaskContext task_context{backend_, resources, scene_, tan_half_fov_,
        viewport_width_, viewport_height_, shadowmaps_enabled_, preserve_background, camera_origin_, camera_forward_,
        camera_right_, camera_up_,
        &clip_reprojection_matrix_, secondary ? Vector2D(0.0f, 0.0f) : jitter_ndc_, taa_enabled_ && !secondary};
    task_context.secondary_view = secondary;
    task_context.debug_view = debug_view_ != 0 && !secondary;
    task_context.rt_sun_shadows = rt_sun_shadows_ && !secondary;
    task_context.rt_reflections = rt_reflections_ && !secondary;
    task_context.flashlight = flashlight_active_ ? &flashlight_ : nullptr;
    task_context.hdr = hdr_;
    task_context.auto_exposure = secondary ? 0u : auto_exposure_;
    task_context.exposure = frame_exposure_;
    task_context.bloom_enabled = bloom_enabled_ && !secondary;
    task_context.bloom_amount = GetSourceBloomAmount();
    task_context.output_scale = view_output_scale_;
    (secondary ? reflection_graph_ : render_graph_).Execute(task_context);
}

void RenderImpl::FinalizeFrame(bool preserve_background, RenderBackendResources& resources, bool secondary)
{
    // GpuApi maps kUndefined to DX12 COMMON. Return both imports to it before the DX9 reads.
    TransitionRenderImage(backend_, resources.color_texture, gpu::ImageLayout::kUndefined);
    TransitionRenderImage(backend_, resources.shared_depth_texture, gpu::ImageLayout::kUndefined);
    if (resources.background_texture)
        TransitionRenderImage(backend_, resources.background_texture, gpu::ImageLayout::kUndefined);
    SubmitRenderCommandsAndWait(backend_);
    if (secondary)
    {
        CompositeDX9Frame(preserve_background);
        return;
    }
    exposure_frame_ = auto_exposure_task_.Resolve(&exposure_measurement_) ? gpGlobals->framecount : -1;
    bloom_frame_ = bloom_enabled_ ? gpGlobals->framecount : -1;
    previous_view_projection_matrix_ = current_view_projection_matrix_;
    has_previous_view_projection_ = true;
    scene_.grid_staging.reset();
    CompositeDX9Frame(preserve_background);
}

void RenderImpl::UpdateRenderableEntities(CClientRenderablesList const* renderables)
{
    if (!backend_.device)
    {
        return;
    }

    EnsureRenderCommandBuffer(backend_);
    auto draw_buffer_sizes = [&]()
    {
        return std::array{
            scene_.transforms.GpuBuffer()->GetSize(), scene_.instances.GpuBuffer()->GetSize(),
            scene_.prev_transforms.GpuBuffer()->GetSize(), scene_.prev_bones.GpuBuffer()->GetSize(),
            scene_.bones.GpuBuffer()->GetSize(), scene_.ambient_cubes.GpuBuffer()->GetSize(),
            scene_.static_colors.GpuBuffer()->GetSize(), scene_.materials.GpuBuffer()->GetSize()
        };
    };
    auto previous_buffer_sizes = draw_buffer_sizes();
    uint32_t texture_count_before_update = texture_manager_.GetTextureCount();
    if (!has_previous_view_projection_ && scene_.track_motion)
        scene_.motion_history = {};
    {
        frame_timing::Scope t("Adapter");
        engine_adapter_.UpdateRenderableEntities(scene_, renderables, backend_.device, *backend_.cmd_buffer,
            backend_.image_layouts, texture_manager_, material_manager_);
    }
    {
        frame_timing::Scope t("AnimatedTextures");
        material_manager_.UpdateAnimatedTextures(backend_.device, *backend_.cmd_buffer, backend_.image_layouts,
            scene_, texture_manager_);
    }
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
    uint32_t texture_count_after_update = texture_manager_.GetTextureCount();
    bool buffers_grew = previous_buffer_sizes != draw_buffer_sizes();
    if (buffers_grew || texture_count_after_update != texture_count_before_update || texture_count_after_update != bound_texture_count_)
    {
        frame_timing::Scope t("Rebind");
        UpdateDrawBindings();
        sky_render_task_.UpdateBindings(backend_resources_, scene_, texture_manager_);
        bound_texture_count_ = texture_count_after_update;
    }
}

static std::unique_ptr<RenderImpl> renderer;

RenderNext* GetRenderNextInstance()
{
    if (!renderer)
        renderer = std::make_unique<RenderImpl>();
    return renderer.get();
}

void DestroyRenderNextInstance()
{
    // The D3D12 driver joins worker threads on device destruction. Do this before DLL detach.
    if (renderer)
    {
        renderer->Shutdown();
        renderer.reset();
    }
}

CON_COMMAND_F(reloadpipelines, "Reload render_next GPU pipelines.", FCVAR_CLIENTDLL)
{
    if (renderer)
        renderer->ReloadPipelines();
}

CON_COMMAND_F(bakemap, "bakemap <paths>: bake the RenderNext lightmaps of this map again with vrad_rt, "
    "<paths> indirect light paths per sample (1-1024), and reload them when done.", FCVAR_CLIENTDLL)
{
    int const rays = args.ArgC() == 2 ? atoi(args[1]) : 0;
    if (rays < 1 || rays > 1024)
    {
        Msg("Usage: bakemap <paths per sample, 1-1024>\n");
        return;
    }
    if (!renderer || !r_rendernext.GetBool() || !engine->IsInGame())
    {
        Warning("bakemap: load a map with r_rendernext 1 first.\n");
        return;
    }
    // Later loads of this and other maps read the cache of the same path count.
    static ConVarRef bake_rays("r_dynamic_shadows_bake_rays");
    bake_rays.SetValue(rays);
    // The bake writes the Full set: show it even without dynamic shadows.
    static ConVarRef lightmaps("r_rendernext_lightmaps");
    lightmaps.SetValue(3);
    RequestLightmapRebake(rays);
    Msg("bakemap: baking with %d paths per sample, the game waits for vrad_rt...\n", rays);
}

#else

class RenderNull : public RenderNext
{
public:
    void Init() override {}
    void Shutdown() override {}
    void LoadLevel(char const* level_name) override {}
    bool RenderView(CViewSetup const&, float, bool, bool, CClientRenderablesList const*) override { return false; }
    bool DrawsEntity(IClientRenderable const* renderable) const override { return false; }
    void ReloadPipelines() override {}
};

RenderNext* GetRenderNextInstance()
{
    static RenderNull instance;
    return &instance;
}

void DestroyRenderNextInstance()
{
    GetRenderNextInstance()->Shutdown();
}

#endif

