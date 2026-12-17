#pragma once

#include "flashlight.h"
#include "render_graph.h"
#include "render_scene.h"
#include "render_settings.h"
#include "render_types.h"
#include "world_partition.h"
#include "../backend/render_backend.h"
#include "../tasks/copy_depth_task.h"
#include "../tasks/draw_scene_task.h"
#include "../tasks/sky_render_task.h"
#include "../tasks/postprocess/auto_exposure_task.h"
#include "../tasks/postprocess/post_process_task.h"
#include "../tasks/postprocess/taa_task.h"
#include "../tasks/raytracing/rt_task.h"
#include "../tasks/shadows/render_shadowmaps_task.h"

#include "mathlib/vmatrix.h"

#include <array>
#include <cfloat>
#include <cstdint>

class OutputTarget;
class TextureTable;

// One view to draw, as the host sees it.
struct ViewDesc
{
    // World to clip space with the host's projection (column vectors). The host keeps drawing into the
    // shared depth buffer with it, so RenderNext rasterizes on the same sample grid.
    VMatrix view_projection;
    // Tangents of the half field of view: horizontal, vertical.
    Vector2D tan_half_fov;
    Vector origin;
    Vector forward;
    Vector right;
    Vector up;
    float z_near = 1.0f;
    float z_far = 2.0f;
    // Source's height clip: with clip_sign 1, geometry below clip_z is clipped (the water reflection);
    // with -1, geometry above it (the refraction). -FLT_MAX: none.
    float clip_z = -FLT_MAX;
    float clip_sign = 1.0f;
    // Pixels the view draws nothing in keep the fog color, which Source clears the refraction to.
    bool clear_to_fog = false;
    // water.cpp's water overbright factor: 4 with integer HDR, where Source renders the
    // reflection at 1/4, otherwise 1.
    float water_overbright = 1.0f;
    // The host's fog: mode (0 none, 1 linear, 2 linear below fog_z), range, height and color, and the
    // highest density it reaches.
    uint32_t fog_mode = 0;
    float fog_start = 0.0f;
    float fog_end = 0.0f;
    float fog_z = 0.0f;
    float fog_color[3] = {};
    float fog_max_density = 1.0f;
    // The host's linear exposure, applied to the lighting, and this view's scale of it. Source draws
    // the water reflection at 1/4: the 8-bit path scales the lighting, the HDR path its output.
    float exposure = 1.0f;
    float exposure_scale = 1.0f;
    // Samples per pixel for alpha to coverage, and the host's fullbright mode.
    uint32_t coverage_samples = 1;
    uint32_t fullbright = 0;
    // The host's target already holds this view's background (its 3D skybox or fog color).
    bool preserve_background = false;
    // World to clip space for the RenderInstance::kViewModel instances, with the view model field
    // of view and z range. Only the main view draws them.
    VMatrix view_model_projection;
};

// The views a frame draws. The secondary ones have their own targets and share the camera buffers.
enum class ViewKind
{
    kMain,
    // The water reflection, before the main view.
    kReflection,
    // The view below the water seen through it from above, before the main view.
    kRefraction,
    // The 3D skybox, drawn before the main view into the target the main view then keeps as its
    // background.
    kSkybox,
};

// The host's state of this frame, which the views read.
struct FrameInputs
{
    uint32_t frame_index = 0;
    float frame_time = 0.0f;
    // The host's current time in seconds, for the shaders' scrolling.
    float time = 0.0f;
    // The main view draws the water surfaces (RenderInstance::kWater) with the water reflection and
    // refraction views this frame drew, or the latest ones.
    bool draw_water = false;
    // LightmapAtlas::kStyleCount light style values; null for all 0.
    float const* light_styles = nullptr;
    // At most Renderer::kMaxDynamicLights.
    RuntimeLight const* dynamic_lights = nullptr;
    uint32_t dynamic_light_count = 0;
    // The player's flashlight while it is on, and its cookie's texture id.
    Flashlight const* flashlight = nullptr;
    uint32_t flashlight_texture = 0;
    // The host's bloom scale, for the HDR bloom.
    float bloom_amount = 0.0f;
    // The main view's detail sprites, back to front, and their material. The translucent pass draws
    // them before the other translucent surfaces.
    DetailQuad const* detail_quads = nullptr;
    uint32_t detail_quad_count = 0;
    uint32_t detail_material = 0;
};

// RenderNext's renderer: the GPU scene, the render graphs and their tasks, and the camera history.
// The host loads the scene into Scene() and the texture table, then draws views with ViewDesc and
// FrameInputs. Every call may throw std::exception; the host then stops using the views it was drawing.
class Renderer
{
public:
    static constexpr uint32_t kMaxDynamicLights = 32;

    // Creates the device on the adapter the host presents from. The shaders directory is next to
    // shader_source_file.
    void CreateDevice(OutputTarget& output, char const* shader_source_file);
    // After the host loaded its fallback texture (id 0): creates the scene buffers and the tasks.
    void Initialize(TextureTable const& textures);
    // Waits for the GPU and drops the output's targets.
    void Shutdown();

    // The device and the scene the host loads the level into.
    RenderBackendContext& Backend() { return backend_; }
    RenderScene& Scene() { return scene_; }

    // Level loading: BeginSceneLoad, then the host fills Scene() and the texture table, including
    // the sky faces, then FinishSceneLoad uploads the scene.
    void BeginSceneLoad();
    void FinishSceneLoad(RenderSettings const& settings, FrameInputs const& inputs);
    // Releases the level's GPU state before the host releases its own.
    void UnloadScene();
    // After the host rebuilt Scene().lightmap_atlas.
    void ReloadLightmaps();

    // Entity updates: BeginEntityUpdate, then the host updates Scene()'s instances and the texture
    // table, then FinishEntityUpdate uploads them.
    void BeginEntityUpdate();
    void FinishEntityUpdate();

    // The connected world that contains point, or 0 for all of them.
    WorldPartition::Id WorldAt(float const* point, RenderSettings const& settings) const;

    // The main view. BeginMainView takes the output's targets; false leaves the view to the host.
    // The host may then reload the lightmaps. SelectMainView selects the camera's world, the shadow
    // maps and the flashlight's; the host updates the entities, and DrawMainView draws the view and
    // composites it into the output.
    bool BeginMainView(OutputTarget& output, RenderSettings const& settings, bool preserve_background);
    void SelectMainView(RenderSettings const& settings, Vector const& origin, Flashlight const* flashlight);
    void DrawMainView(OutputTarget& output, ViewDesc const& view, FrameInputs const& inputs,
        RenderSettings const& settings);
    // A view besides the main one, in the given world. It reuses the main view's shadow maps, keeps
    // only static shadows and leaves the main view's TAA, velocity and exposure state alone. The 3D
    // skybox is written like Source's, 8-bit with the view's exposure, also with HDR: the main view
    // reads it back as its background.
    bool BeginSecondaryView(OutputTarget& output, ViewKind kind);
    void DrawSecondaryView(OutputTarget& output, ViewKind kind, ViewDesc const& view, FrameInputs const& inputs,
        RenderSettings const& settings, WorldPartition::Id world);
    // After an exception in a view: drops its targets and the recorded commands.
    void AbortView(ViewKind kind);

    // The camera history of the main view, which TAA and the velocity read.
    bool HasHistory() const { return has_previous_view_projection_; }
    void ResetHistory();

    // Results of the main view of a frame.
    // True once for a frame whose main view drew a debug view, for the host to show it unmodified.
    bool TakeDebugView(uint32_t frame_index)
    {
        bool const drew = debug_frame_ == int64_t(frame_index);
        debug_frame_ = -1;
        return drew;
    }
    bool DrewBloom(uint32_t frame_index) const { return bloom_frame_ == int64_t(frame_index); }
    // The exposure metering of the frame, or null.
    AutoExposureTask::Measurement const* GetExposureMeasurement(uint32_t frame_index) const
    {
        return exposure_frame_ == int64_t(frame_index) ? &exposure_measurement_ : nullptr;
    }
    AutoExposureTask& GetAutoExposure() { return auto_exposure_task_; }

    gpu::PipelineReloadResult ReloadPipelines();

private:
    RenderBackendResources& Resources(ViewKind kind);
    void ClearSharedTargets(RenderBackendResources& resources);
    void ReleaseLevelTargets();
    void RefreshShadowmaps(RenderSettings const& settings);
    void UpdateDrawBindings();
    void UploadLightStyles(float const* values);
    void UploadDynamicLights(RuntimeLight const* lights, uint32_t count);
    void SelectFeatures(RenderSettings const& settings);
    void PrepareFrame(ViewDesc const& view, FrameInputs const& inputs, RenderSettings const& settings,
        RenderBackendResources& resources, bool secondary);
    void DrawScene(bool preserve_background, FrameInputs const& inputs, RenderSettings const& settings,
        RenderBackendResources& resources, bool secondary);
    void FinalizeFrame(OutputTarget& output, bool preserve_background, FrameInputs const& inputs,
        RenderBackendResources& resources, bool secondary);

private:
    RenderBackendContext backend_;
    RenderBackendResources backend_resources_;
    RenderGraph render_graph_;
    // The secondary views' targets, sharing the camera buffers, and their graph.
    RenderBackendResources reflection_resources_;
    RenderBackendResources refraction_resources_;
    RenderBackendResources skybox_resources_;
    RenderGraph secondary_graph_;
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
    TextureTable const* textures_ = nullptr;
    uint32_t bound_texture_count_ = 0;
    std::array<float, LightmapAtlas::kStyleCount> light_style_values_ = {};
    gpu::BufferPtr light_style_staging_buffer_;
    gpu::BufferPtr dynamic_light_staging_buffer_;
    uint32_t dynamic_light_count_ = 0;
    // Entity update: the draw buffer sizes and texture count before the host's changes.
    std::array<uint64_t, 8> entity_buffer_sizes_ = {};
    uint32_t entity_texture_count_ = 0;
    uint32_t viewport_width_ = 0;
    uint32_t viewport_height_ = 0;
    bool shadowmaps_enabled_ = false;
    bool shadow_warning_ = false;
    bool rt_sun_shadows_ = false;
    bool rt_reflections_ = false;
    int debug_view_ = 0;
    bool taa_enabled_ = false;
    bool hdr_ = false;
    uint32_t auto_exposure_ = 0;
    bool bloom_enabled_ = false;
    float frame_exposure_ = 1.0f;
    float view_output_scale_ = 1.0f;
    // The secondary view's fill with the fog color (ViewDesc::clear_to_fog).
    bool view_clear_to_fog_ = false;
    float view_fog_color_[3] = {};
    int64_t debug_frame_ = -1;
    int64_t bloom_frame_ = -1;
    int64_t exposure_frame_ = -1;
    AutoExposureTask::Measurement exposure_measurement_;
    Vector2D tan_half_fov_;
    Vector camera_origin_;
    Vector camera_forward_;
    Vector camera_right_;
    Vector camera_up_;
    VMatrix previous_view_projection_matrix_ = {};
    VMatrix current_view_projection_matrix_ = {};
    VMatrix clip_reprojection_matrix_ = {};
    VMatrix previous_view_model_matrix_ = {};
    VMatrix current_view_model_matrix_ = {};
    Vector2D jitter_ndc_ = Vector2D(0.0f, 0.0f);
    bool has_previous_view_projection_ = false;
};
