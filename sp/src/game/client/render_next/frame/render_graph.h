#pragma once

#include "../backend/render_backend.h"
#include "../scene/render_scene.h"
#include "../render_next.h"
#include "mathlib/vmatrix.h"

#include <array>
#include <vector>

struct RenderTaskContext
{
    RenderBackendContext& backend;
    RenderBackendResources& backend_resources;
    RenderScene& scene;
    Vector2D tan_half_fov;
    uint32_t viewport_width = 0;
    uint32_t viewport_height = 0;
    bool shadowmaps_enabled = false;
    bool preserve_background = false;
    Vector camera_origin;
    Vector camera_forward;
    Vector camera_right;
    Vector camera_up;
    VMatrix const* clip_reprojection = nullptr; // current clip -> previous clip, row-vector convention
    Vector2D jitter_ndc = Vector2D(0.0f, 0.0f);
    bool taa_enabled = false;
    // A view besides the main one (the water reflection): no TAA history, velocity or readbacks.
    bool secondary_view = false;
    // HDR: linear scale of the tone mapped color (Source renders the water reflection at 1/4).
    float output_scale = 1.0f;
    // r_rendernext_hdr: scene color is linear RGBA16F and PostProcessTask writes the shared 8-bit target.
    bool hdr = false;
    // r_rendernext_autoexposure mode (0: Source measures the framebuffer) and the exposure the frame
    // was rendered with, which AutoExposureTask removes to meter scene luminance.
    uint32_t auto_exposure = 0;
    float exposure = 1.0f;
    // r_rendernext_bloom: PostProcessTask blooms the HDR color, scaled by Source's bloom amount.
    bool bloom_enabled = false;
    float bloom_amount = 0.0f;
    bool debug_view = false;
    // r_dynamic_shadows 2: RayTracingTask traces the sun; the opaque pass reads its visibility.
    bool rt_sun_shadows = false;
    gpu::ImagePtr rt_sun_visibility;
    // r_rendernext_rt_reflections: RayTracingTask traces mirror rays; the opaque pass reads their radiance.
    bool rt_reflections = false;
    gpu::ImagePtr rt_reflection;
    // The player's flashlight while it is on, for its shadow map.
    RenderNextFlashlight const* flashlight = nullptr;
};

class RenderTask
{
public:
    virtual ~RenderTask() = default;
    virtual char const* GetName() const = 0;
    virtual void Execute(RenderTaskContext& context) = 0;
};

class RenderGraph
{
public:
    void Reset();
    void AddTask(RenderTask& task);
    void Execute(RenderTaskContext& context) const;

private:
    std::vector<RenderTask*> tasks_;
};
