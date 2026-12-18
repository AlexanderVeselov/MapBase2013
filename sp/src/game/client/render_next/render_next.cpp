#include "render_next.h"

#ifdef SOURCE_SDK_RENDER_NEXT

#include "core/frame_timing.h"
#include "core/renderer.h"
#include "core/render_settings.h"
#include "backend/render_backend.h"
#include "source_adapter/dx9_interop.h"
#include "source_adapter/source_adapter.h"
#include "source_adapter/source_render_settings.h"
#include "source_adapter/bsp/bsp_loader.h"
#include "source_adapter/lighting/source_flashlight.h"
#include "source_adapter/lighting/source_static_prop_lighting.h"
#include "source_adapter/materials/source_material_manager.h"
#include "source_adapter/materials/source_texture_manager.h"
#include "iscenerenderer.h"
#include "mathlib/vmatrix.h"
#include "convar.h"
#include "cdll_client_int.h"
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

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <exception>
#include <memory>
#include <vector>

ConVar r_rendernext("r_rendernext", "1", 0,
    "Use RenderNext for the main view. Set to 0 to compare against the original Source renderer.");
extern ConVar r_dynamic_shadows; // source_render_settings.cpp
float GetSourceBloomAmount(); // viewpostprocess.cpp

static ConVar r_rendernext_exposure_debug("r_rendernext_exposure_debug", "0", 0,
    "RenderNext auto exposure: 1 = show the metering on screen, 2 = also print it to the console once a second.",
    true, 0.0f, true, 2.0f);
static ConVar r_rendernext_water_surface("r_rendernext_water_surface", "1", FCVAR_ARCHIVE,
    "Draw the water surface with RenderNext, with the water reflection and refraction it drew, instead of "
    "Source's Water shader.");
static ConVar r_rendernext_water_refraction("r_rendernext_water_refraction", "1", FCVAR_ARCHIVE,
    "Render the water refraction view with RenderNext instead of Source's DX9 scene redraw.");
static ConVar r_rendernext_water_reflection("r_rendernext_water_reflection", "1", FCVAR_ARCHIVE,
    "Render the water reflection view with RenderNext instead of Source's DX9 scene redraw.");
static ConVar r_rendernext_3dsky("r_rendernext_3dsky", "1", FCVAR_ARCHIVE,
    "Render the 3D skybox with RenderNext instead of Source.");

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

// RenderNext in Source: reads Source's views, settings and entities for the Renderer, and loads the
// level's scene with the Source adapter.
class SourceRenderNext
{
public:
    void Init();
    void Shutdown();
    void LoadLevel(char const* level_name);
    // Release the level's scene before the engine loads the next map: a 32-bit process cannot hold both.
    void UnloadLevel();
    bool RenderView(CViewSetup const& view_setup, float fog_max_density, bool preserve_background, bool view_models,
        CClientRenderablesList const* renderables, unsigned short const* detail_leaves, int detail_leaf_count,
        int water_flags);
    bool DrawsWaterSurface() const { return water_surface_frame_ == gpGlobals->framecount; }
    bool RenderReflection(CViewSetup const& view_setup, float clip_z, float fog_max_density,
        CClientRenderablesList const* renderables);
    bool RenderRefraction(CViewSetup const& view_setup, float clip_z, float fog_max_density,
        CClientRenderablesList const* renderables);
    bool RenderSkybox(CViewSetup const& view_setup, Vector const& sky_origin, float fog_max_density,
        CClientRenderablesList const* renderables);
    ISceneRenderer::AutoExposure_t UpdateAutoExposure(float min_exposure, float max_exposure, float current_exposure,
        float* value);
    bool DrawsBloom() const { return ready_ && renderer_.DrewBloom(uint32_t(gpGlobals->framecount)); }
    bool OwnsFlashlight() const;
    void SetFlashlight(FlashlightState_t const& state)
    {
        flashlight_ = MakeSourceFlashlight(state);
        flashlight_frame_ = gpGlobals->framecount;
    }

    // The loaded level's scene while RenderNext draws it, for the light editor.
    RenderScene* EditableScene()
    {
        return ready_ && level_loaded_ && r_rendernext.GetBool() ? &renderer_.Scene() : nullptr;
    }

    bool DrawsEntity(IClientRenderable const* renderable) const
    {
        return adapter_.DrawsEntity(renderable);
    }
    void ReloadPipelines();
    void PresentDebugView();

private:
    // The view of view_setup in Source's current render context.
    ViewDesc MakeViewDesc(CViewSetup const& view_setup, float fog_max_density, float clip_z, bool preserve_background,
        ViewKind kind) const;
    // This frame's light styles, the dynamic lights of world and the flashlight.
    FrameInputs GatherFrameInputs(WorldPartition::Id world);
    void UpdateRenderableEntities(CClientRenderablesList const* renderables, bool view_models);
    // A view before the main one, in the world that contains world_origin.
    bool RenderSecondaryView(ViewKind kind, CViewSetup const& view_setup, Vector const& world_origin, float clip_z,
        float fog_max_density, CClientRenderablesList const* renderables);

private:
    Renderer renderer_;
    SourceAdapter adapter_;
    Dx9OutputTarget output_;
    // Source's console variables, read at the start of each view.
    RenderSettings settings_;
    SourceTextureManager texture_manager_;
    SourceMaterialManager material_manager_;
    // GatherFrameInputs's storage.
    std::array<float, LightmapAtlas::kStyleCount> light_styles_ = {};
    std::array<RuntimeLight, Renderer::kMaxDynamicLights> dynamic_lights_ = {};
    // The main view's detail sprites.
    std::vector<DetailQuad> detail_quads_;
    // The player's flashlight, published each frame by CFlashlightEffect while it is on.
    Flashlight flashlight_ = {};
    int flashlight_frame_ = -1000;
    uint32_t flashlight_texture_ = 0;
    int composited_frame_ = -1000;
    // The frames of the last water reflection and refraction RenderNext drew, and of the last
    // main view that drew the water surface.
    int reflection_frame_ = -1000;
    int refraction_frame_ = -1000;
    int water_surface_frame_ = -1000;
    bool initialized_ = false;
    bool ready_ = false;
    // Between UnloadLevel and LoadLevel there is no scene to draw.
    bool level_loaded_ = false;
    bool release_callback_registered_ = false;
    double exposure_print_time_ = 0.0;
    double exposure_update_time_ = 0.0;
    int exposure_adapted_frame_ = -1;
};

static_assert(SourceLightAdapter::kMaxDynamicLights == Renderer::kMaxDynamicLights, "dynamic light limit");

void SourceRenderNext::Init()
{
    if (!initialized_)
    {
        initialized_ = true;
        InstallSourceLog();
        try
        {
            renderer_.CreateDevice(output_, __FILE__);
            RenderBackendContext& backend = renderer_.Backend();
            texture_manager_.LoadTexture(backend.device, *backend.cmd_buffer, backend.image_layouts, "");
            renderer_.Initialize(texture_manager_);
            ready_ = true;
        }
        catch (std::exception const& error)
        {
            output_.Release();
            Warning("RenderNext initialization failed: %s\n", error.what());
        }
    }

    if (ready_ && !release_callback_registered_)
    {
        materials->AddReleaseFunc(ReleaseDX9Interop);
        release_callback_registered_ = true;
    }
}

void SourceRenderNext::Shutdown()
{
    ready_ = false;
    if (release_callback_registered_)
    {
        materials->RemoveReleaseFunc(ReleaseDX9Interop);
        release_callback_registered_ = false;
    }
    renderer_.Shutdown();
    output_.Release();
}

// RenderNext lights the world and its models with the flashlight while this
// view composites; Source's own passes then reach only what it still draws.
bool SourceRenderNext::OwnsFlashlight() const
{
    return ready_ && r_rendernext.GetBool() && gpGlobals->framecount - composited_frame_ <= 2;
}

void SourceRenderNext::UnloadLevel()
{
    if (!ready_)
        return;

    renderer_.UnloadScene();
    texture_manager_.Reset();
    material_manager_.Reset();
    adapter_.UnloadWorld();
    level_loaded_ = false;
}

void SourceRenderNext::LoadLevel(char const* level_name)
{
    if (!ready_)
        return;

    ReadSourceRenderSettings(settings_);
    renderer_.BeginSceneLoad();
    texture_manager_.Reset();
    material_manager_.Reset();
    RenderBackendContext& backend = renderer_.Backend();
    RenderScene& scene = renderer_.Scene();
    adapter_.BuildWorldScene(level_name, scene, backend.device, *backend.cmd_buffer, backend.image_layouts,
        texture_manager_, material_manager_);
    EnsureRenderCommandBuffer(backend);
    adapter_.LoadSkybox(scene, backend.device, *backend.cmd_buffer, backend.image_layouts, texture_manager_);
    renderer_.FinishSceneLoad(settings_, GatherFrameInputs(scene.active_world));
    level_loaded_ = true;
}

ViewDesc SourceRenderNext::MakeViewDesc(CViewSetup const& view_setup, float fog_max_density, float clip_z,
    bool preserve_background, ViewKind kind) const
{
    ViewDesc view;
    // Source continues drawing into the shared depth buffer using this camera.
    VMatrix view_matrix, projection_matrix, world_to_pixels;
    render->GetMatricesForView(view_setup, &view_matrix, &projection_matrix, &view.view_projection, &world_to_pixels);
    view.tan_half_fov.Init(1.f / Max(fabsf(projection_matrix[0][0]), .01f),
        1.f / Max(fabsf(projection_matrix[1][1]), .01f));
    view.origin = view_setup.origin;
    AngleVectors(view_setup.angles, &view.forward, &view.right, &view.up);
    view.z_near = view_setup.zNear;
    view.z_far = view_setup.zFar;
    // CViewRender::DrawViewModels's view.
    CViewSetup view_model_setup(view_setup);
    view_model_setup.zNear = view_setup.zNearViewmodel;
    view_model_setup.zFar = view_setup.zFarViewmodel;
    view_model_setup.fov = view_setup.fovViewmodel;
    view_model_setup.m_flAspectRatio = engine->GetScreenAspectRatio();
    VMatrix view_model_view, view_model_projection, view_model_pixels;
    render->GetMatricesForView(view_model_setup, &view_model_view, &view_model_projection, &view.view_model_projection,
        &view_model_pixels);
    view.clip_z = clip_z;
    // CBaseWorldView::PushView: the reflection renders above its height, the refraction below it,
    // on the background CAboveWaterView::CRefractionView clears to the water's fog color.
    view.clip_sign = kind == ViewKind::kRefraction && clip_z != -FLT_MAX ? -1.0f : 1.0f;
    view.clear_to_fog = kind == ViewKind::kRefraction;

    CMatRenderContextPtr render_context(materials);
    view.fog_mode = render_context->GetFogMode();
    render_context->GetFogDistances(&view.fog_start, &view.fog_end, &view.fog_z);
    unsigned char fog_color[3] = {};
    render_context->GetFogColor(fog_color);
    for (int i = 0; i < 3; ++i)
        view.fog_color[i] = fog_color[i] / 255.0f;
    view.fog_max_density = fog_max_density;

    bool const integer_hdr = g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER;
    // Source applies this exposure to linear lighting before writing the 8-bit framebuffer.
    view.exposure = integer_hdr ? render_context->GetToneMappingScaleLinear().x : 1.0f;
    // Source renders the water reflection at 1/4 of the exposure (SetLightmapScaleForWater in
    // viewrender.cpp). The render context still reports the unscaled value.
    view.exposure_scale = kind == ViewKind::kReflection && integer_hdr ? 0.25f : 1.0f;
    view.water_overbright = integer_hdr ? 4.0f : 1.0f;

    static ConVarRef alpha_coverage("mat_alphacoverage", true);
    view.coverage_samples = alpha_coverage.IsValid() && alpha_coverage.GetBool()
        ? (std::max)(1, materials->GetCurrentConfigForVideoCard().m_nAASamples) : 1;
    static ConVarRef mat_fullbright("mat_fullbright", true);
    view.fullbright = mat_fullbright.IsValid() ? static_cast<uint32_t>(mat_fullbright.GetInt()) : 0u;
    view.preserve_background = preserve_background;
    return view;
}

FrameInputs SourceRenderNext::GatherFrameInputs(WorldPartition::Id world)
{
    RenderScene const& scene = renderer_.Scene();
    FrameInputs inputs;
    inputs.frame_index = uint32_t(gpGlobals->framecount);
    inputs.frame_time = gpGlobals->frametime;
    inputs.time = gpGlobals->curtime;
    adapter_.light_adapter_.GetLightStyleValues(scene, light_styles_.data(), uint32_t(light_styles_.size()));
    inputs.light_styles = light_styles_.data();
    inputs.dynamic_light_count = adapter_.light_adapter_.GetDynamicLights(scene, world, dynamic_lights_.data());
    inputs.dynamic_lights = dynamic_lights_.data();
    if (gpGlobals->framecount - flashlight_frame_ <= 1)
    {
        inputs.flashlight = &flashlight_;
        inputs.flashlight_texture = flashlight_texture_;
    }
    inputs.bloom_amount = GetSourceBloomAmount();
    return inputs;
}

bool SourceRenderNext::RenderView(CViewSetup const& view_setup, float fog_max_density, bool preserve_background,
    bool view_models, CClientRenderablesList const* renderables, unsigned short const* detail_leaves,
    int detail_leaf_count, int water_flags)
{
    if (!ready_ || !level_loaded_)
        return false;

    if (!r_rendernext.GetBool())
    {
        if (renderer_.HasHistory())
            renderer_.ResetHistory();
        return false;
    }

    ReadSourceRenderSettings(settings_);
    frame_timing::BeginFrame(settings_.hitch_ms, uint32_t(gpGlobals->framecount));
    frame_timing::Scope frame_scope("#RenderView");
    try
    {
        if (!renderer_.BeginMainView(output_, settings_, preserve_background))
            return false;
        RenderScene& scene = renderer_.Scene();
        if (RefreshLightmapAtlas(scene.lightmap_atlas, scene.no_sun_texture != nullptr))
        {
            ApplyBakedLeafAmbient(scene.lightmap_atlas.leaf_ambient);
            renderer_.ReloadLightmaps();
        }
        bool const flashlight = gpGlobals->framecount - flashlight_frame_ <= 1;
        renderer_.SelectMainView(settings_, view_setup.origin, flashlight ? &flashlight_ : nullptr);
        if (flashlight)
        {
            RenderBackendContext& backend = renderer_.Backend();
            EnsureRenderCommandBuffer(backend);
            flashlight_texture_ = texture_manager_.LoadTexture(backend.device, *backend.cmd_buffer,
                backend.image_layouts, flashlight_.texture, SourceTextureManager::Usage::kSrgb);
        }
        if (adapter_.detail_props_.NeedsMaterial())
        {
            RenderBackendContext& backend = renderer_.Backend();
            EnsureRenderCommandBuffer(backend);
            adapter_.detail_props_.ResolveMaterial(scene, backend.device, *backend.cmd_buffer, backend.image_layouts,
                texture_manager_, material_manager_);
        }
        adapter_.detail_props_.UpdateMaterial(scene);
        { frame_timing::Scope t("Entities"); UpdateRenderableEntities(renderables, view_models); }
        ViewDesc const view = MakeViewDesc(view_setup, fog_max_density, -FLT_MAX, preserve_background, ViewKind::kMain);
        FrameInputs inputs = GatherFrameInputs(scene.active_world);
        {
            frame_timing::Scope t("DetailProps");
            adapter_.detail_props_.Collect(view.origin, view.forward, view.right, view.up, view.tan_half_fov,
                detail_leaves, detail_leaf_count, detail_quads_);
        }
        inputs.detail_quads = detail_quads_.data();
        inputs.detail_quad_count = uint32_t(detail_quads_.size());
        inputs.detail_material = adapter_.detail_props_.Material();
        // The water surface reads the reflection and refraction RenderNext drew; while Source draws
        // either of them, Source draws the surface too.
        int const frame = gpGlobals->framecount;
        inputs.draw_water = r_rendernext_water_surface.GetBool() && (water_flags & ISceneRenderer::WATER_SURFACE)
            && r_rendernext_water_reflection.GetBool() && r_rendernext_water_refraction.GetBool()
            && (!(water_flags & ISceneRenderer::WATER_REFLECTION) || reflection_frame_ == frame)
            && (!(water_flags & ISceneRenderer::WATER_REFRACTION) || refraction_frame_ == frame);
        renderer_.DrawMainView(output_, view, inputs, settings_);
        composited_frame_ = frame;
        if (inputs.draw_water)
            water_surface_frame_ = frame;
        return true;
    }
    catch (std::exception const& error)
    {
        Warning("RenderNext frame failed, restoring Source rendering: %s\n", error.what());
        ready_ = false;
        renderer_.AbortView(ViewKind::kMain);
        return false;
    }
}

// Source's water reflection view (CAboveWaterView::CReflectionView), drawn before the main view
// into the reflection render target it has bound. It reuses the shadow maps and bindings of the
// main view, which keeps rendering them every frame.
bool SourceRenderNext::RenderReflection(CViewSetup const& view_setup, float clip_z, float fog_max_density,
    CClientRenderablesList const* renderables)
{
    if (!r_rendernext_water_reflection.GetBool())
        return false;
    // The mirrored eye can be in solid, or inside another world below the water.
    return RenderSecondaryView(ViewKind::kReflection, view_setup, MainViewOrigin(), clip_z, fog_max_density,
        renderables);
}

// Source's view below the water seen from above it (CAboveWaterView::CRefractionView), drawn before
// the main view into the refraction render target it has bound, with the water's fog volume set.
bool SourceRenderNext::RenderRefraction(CViewSetup const& view_setup, float clip_z, float fog_max_density,
    CClientRenderablesList const* renderables)
{
    if (!r_rendernext_water_refraction.GetBool())
        return false;
    return RenderSecondaryView(ViewKind::kRefraction, view_setup, MainViewOrigin(), clip_z, fog_max_density,
        renderables);
}

bool SourceRenderNext::RenderSkybox(CViewSetup const& view_setup, Vector const& sky_origin, float fog_max_density,
    CClientRenderablesList const* renderables)
{
    if (!r_rendernext_3dsky.GetBool())
        return false;
    // CSkyboxView::DrawInternal's visibility: the sky camera's area, wherever the scaled eye is.
    return RenderSecondaryView(ViewKind::kSkybox, view_setup, sky_origin, -FLT_MAX, fog_max_density, renderables);
}

bool SourceRenderNext::RenderSecondaryView(ViewKind kind, CViewSetup const& view_setup, Vector const& world_origin,
    float clip_z, float fog_max_density, CClientRenderablesList const* renderables)
{
    if (!ready_ || !level_loaded_ || !r_rendernext.GetBool())
        return false;
    // Wait for the main view to set up the frame state the secondary views reuse.
    if (gpGlobals->framecount - composited_frame_ > 2)
        return false;

    bool const skybox = kind == ViewKind::kSkybox;
    ReadSourceRenderSettings(settings_);
    // This pass runs before the main view, including on the frame of a teleport.
    WorldPartition::Id const world = renderer_.WorldAt(world_origin.Base(), settings_);
    // Without its own world the skybox view would draw the whole level from the sky camera.
    if (skybox && !world)
        return false;
    bool const refraction = kind == ViewKind::kRefraction;
    frame_timing::Scope frame_scope(skybox ? "Skybox" : refraction ? "Refraction" : "Reflection");
    RenderScene& scene = renderer_.Scene();
    try
    {
        if (!renderer_.BeginSecondaryView(output_, kind))
            return false;
        FrameInputs inputs = GatherFrameInputs(world);
        // The player's flashlight is in the main view's coordinates.
        if (skybox)
            inputs.flashlight = nullptr;
        scene.track_motion = false;
        { frame_timing::Scope t(skybox ? "SkyEntities" : refraction ? "RefrEntities" : "ReflEntities"); UpdateRenderableEntities(renderables, false); }
        scene.track_motion = true;
        renderer_.DrawSecondaryView(output_, kind, MakeViewDesc(view_setup, fog_max_density, clip_z, false, kind),
            inputs, settings_, world);
        if (kind == ViewKind::kReflection)
            reflection_frame_ = gpGlobals->framecount;
        else if (refraction)
            refraction_frame_ = gpGlobals->framecount;
        return true;
    }
    catch (std::exception const& error)
    {
        scene.track_motion = true;
        Warning("RenderNext %s failed, restoring Source rendering: %s\n", skybox ? "3D skybox" : refraction ? "refraction" : "reflection",
            error.what());
        ready_ = false;
        renderer_.AbortView(kind);
        return false;
    }
}

// Source still renders native entities, bloom and color correction after the world.
// Show diagnostic values unmodified after those passes, before the HUD.
void SourceRenderNext::PresentDebugView()
{
    if (!ready_ || !renderer_.TakeDebugView(uint32_t(gpGlobals->framecount)))
        return;
    CMatRenderContextPtr context(materials);
    if (context->GetCallQueue())
        return;
    context->Flush();
    try
    {
        output_.CompositeFrame(false, true);
    }
    catch (std::exception const& error)
    {
        Warning("RenderNext diagnostic composite failed: %s\n", error.what());
    }
}

ISceneRenderer::AutoExposure_t SourceRenderNext::UpdateAutoExposure(float min_exposure, float max_exposure,
    float current_exposure, float* value)
{
    AutoExposureTask::Measurement const* measurement = ready_
        ? renderer_.GetExposureMeasurement(uint32_t(gpGlobals->framecount)) : nullptr;
    if (!measurement)
        return ISceneRenderer::AUTO_EXPOSURE_NONE;
    if (measurement->mode == 1)
    {
        *value = measurement->target_ratio;
        return ISceneRenderer::AUTO_EXPOSURE_TARGET_RATIO;
    }
    AutoExposureTask& auto_exposure = renderer_.GetAutoExposure();
    // Source can post-process more than once a frame: adapt once and repeat the result.
    if (exposure_adapted_frame_ == gpGlobals->framecount)
    {
        *value = auto_exposure.GetAdaptedExposure();
        return ISceneRenderer::AUTO_EXPOSURE_EXPOSURE;
    }
    exposure_adapted_frame_ = gpGlobals->framecount;

    // Real time between updates; the first update after a pause adapts by at most a quarter second.
    double const now = Plat_FloatTime();
    float const dt = exposure_update_time_ > 0.0 ? static_cast<float>((std::min)(now - exposure_update_time_, 0.25)) : 0.0f;
    exposure_update_time_ = now;
    ReadSourceRenderSettings(settings_);
    AutoExposureTask::Adaptation const adapted = auto_exposure.Adapt(*measurement, settings_.exposure,
        min_exposure, max_exposure, current_exposure, dt);
    *value = adapted.exposure;

    int const debug = r_rendernext_exposure_debug.GetInt();
    if (debug != 0)
    {
        engine->Con_NPrintf(20, "RenderNext exposure: scene %.2f EV (compensated %.2f), target %.3f, exposure %.3f, "
            "range %.2f - %.2f", measurement->average_ev, adapted.scene_ev, adapted.target, *value,
            adapted.min_exposure, adapted.max_exposure);
        if (debug == 2 && now >= exposure_print_time_)
        {
            exposure_print_time_ = now + 1.0;
            Msg("RenderNext exposure: scene %.2f EV, target %.3f, exposure %.3f -> %.3f (dt %.4f), range %.2f - %.2f\n",
                measurement->average_ev, adapted.target, current_exposure, *value, dt,
                adapted.min_exposure, adapted.max_exposure);
        }
    }
    return ISceneRenderer::AUTO_EXPOSURE_EXPOSURE;
}

void SourceRenderNext::ReloadPipelines()
{
    if (!ready_)
    {
        Warning("reloadpipelines: render backend is not initialized\n");
        return;
    }

    gpu::PipelineReloadResult result = renderer_.ReloadPipelines();
    if (result.success)
    {
        ConMsg("reloadpipelines: reloaded %u pipeline(s)\n", result.reloaded_count);
    }
    else
    {
        Warning("reloadpipelines: reloaded %u pipeline(s) with errors:\n%s\n", result.reloaded_count, result.error.c_str());
    }
}

void SourceRenderNext::UpdateRenderableEntities(CClientRenderablesList const* renderables, bool view_models)
{
    RenderBackendContext& backend = renderer_.Backend();
    RenderScene& scene = renderer_.Scene();
    renderer_.BeginEntityUpdate();
    {
        frame_timing::Scope t("Adapter");
        adapter_.UpdateRenderableEntities(scene, renderables, view_models, backend.device, *backend.cmd_buffer,
            backend.image_layouts, texture_manager_, material_manager_);
    }
    {
        frame_timing::Scope t("AnimatedTextures");
        material_manager_.UpdateAnimatedTextures(backend.device, *backend.cmd_buffer, backend.image_layouts,
            scene, texture_manager_);
    }
    renderer_.FinishEntityUpdate();
}

static std::unique_ptr<SourceRenderNext> renderer;

RenderScene* GetRenderNextEditableScene()
{
    return renderer ? renderer->EditableScene() : nullptr;
}

namespace
{
// RenderNext as CViewRender's scene renderer. It creates the renderer in Init and destroys it in
// Shutdown: the D3D12 driver joins worker threads on device destruction, which must happen before
// DLL detach.
class RenderNextSceneRenderer final : public ISceneRenderer
{
public:
    void Init() override
    {
        if (!renderer)
            renderer = std::make_unique<SourceRenderNext>();
        renderer->Init();
    }
    void Shutdown() override
    {
        if (renderer)
        {
            renderer->Shutdown();
            renderer.reset();
        }
    }
    void LevelInit(char const* map_name) override { if (renderer) renderer->LoadLevel(map_name); }
    void LevelShutdown() override { if (renderer) renderer->UnloadLevel(); }

    bool DrawMainView(CViewSetup const& view, float fog_max_density, bool preserve_background, bool view_models,
        CClientRenderablesList const* renderables, unsigned short const* detail_leaves, int detail_leaf_count,
        int water_flags) override
    {
        return renderer && renderer->RenderView(view, fog_max_density, preserve_background, view_models, renderables,
            detail_leaves, detail_leaf_count, water_flags);
    }
    bool DrawsWaterSurface() const override { return renderer && renderer->DrawsWaterSurface(); }
    bool DrawReflectionView(CViewSetup const& view, float clip_z, float fog_max_density,
        CClientRenderablesList const* renderables) override
    {
        return renderer && renderer->RenderReflection(view, clip_z, fog_max_density, renderables);
    }
    bool DrawRefractionView(CViewSetup const& view, float clip_z, float fog_max_density,
        CClientRenderablesList const* renderables) override
    {
        return renderer && renderer->RenderRefraction(view, clip_z, fog_max_density, renderables);
    }
    bool DrawSkyboxView(CViewSetup const& view, Vector const& sky_origin, float fog_max_density,
        CClientRenderablesList const* renderables) override
    {
        return renderer && renderer->RenderSkybox(view, sky_origin, fog_max_density, renderables);
    }
    bool DrawsRenderable(IClientRenderable const* renderable) const override
    {
        return renderer && renderer->DrawsEntity(renderable);
    }

    bool OwnsFlashlight() const override { return renderer && renderer->OwnsFlashlight(); }
    void SetFlashlight(FlashlightState_t const& state) override { if (renderer) renderer->SetFlashlight(state); }
    bool DrawsBloom() const override { return renderer && renderer->DrawsBloom(); }
    AutoExposure_t UpdateAutoExposure(float min_exposure, float max_exposure, float current_exposure,
        float* value) override
    {
        return renderer ? renderer->UpdateAutoExposure(min_exposure, max_exposure, current_exposure, value)
            : AUTO_EXPOSURE_NONE;
    }
    void PresentDebugView() override { if (renderer) renderer->PresentDebugView(); }
};
}

ISceneRenderer* GetRenderNextSceneRenderer()
{
    static RenderNextSceneRenderer scene_renderer;
    return &scene_renderer;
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

#endif
