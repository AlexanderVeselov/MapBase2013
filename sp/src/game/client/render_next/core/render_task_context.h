#pragma once

#include "gpu_image.hpp"
#include "mathlib/vmatrix.h"

#include <cstdint>

struct DetailQuad;
struct RenderBackendContext;
struct RenderBackendResources;
struct Flashlight;
struct RenderScene;
struct RenderSettings;

struct RenderTaskContext
{
    RenderBackendContext& backend;
    RenderBackendResources& backend_resources;
    RenderScene& scene;
    RenderSettings const& settings;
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
    // A secondary view that fills its background with the fog color (gamma space), as Source clears
    // the water refraction, instead of drawing the sky.
    bool clear_to_fog = false;
    float fog_color[3] = {};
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
    Flashlight const* flashlight = nullptr;
    // The host's frame number and the time since its previous frame in seconds.
    uint32_t frame_index = 0;
    float frame_time = 0.0f;
    // The main view's water surfaces (FrameInputs::draw_water) and the scene colors of the water
    // reflection and refraction views they read; null for one never drawn.
    bool draw_water = false;
    gpu::ImagePtr water_reflection;
    gpu::ImagePtr water_refraction;
    // The view's detail sprites, back to front (FrameInputs).
    DetailQuad const* detail_quads = nullptr;
    uint32_t detail_quad_count = 0;
    uint32_t detail_material = 0;
};
