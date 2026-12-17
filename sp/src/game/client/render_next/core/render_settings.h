#pragma once

#include <cstdint>

// Renderer options, filled by the host once per frame (Source: source_render_settings.cpp, from
// its console variables). Tasks read them through RenderTaskContext::settings and never query the
// host themselves. The defaults are the host's defaults.
struct RenderSettings
{
    // Linear RGBA16F scene color with RenderNext's post-processing; otherwise an 8-bit sRGB scene
    // target like the host's.
    bool hdr = false;
    // Restrict views, local lights and shadow casters to the camera's connected world.
    bool world_partition = true;

    struct Shadows
    {
        uint32_t sun = 0;      // 0: baked, 1: cascaded shadow maps, 2: ray traced
        bool local = true;     // per-pixel local lights with shadow maps, while sun is not 0
        bool local_debug = false; // show the fraction of light the local shadows block
    } shadows;

    struct PostProcess
    {
        // HDR output: 0 = clip like an 8-bit framebuffer, 1 = AgX, 2 = Khronos PBR Neutral,
        // 3 = ACES (Hill fit), 4 = Uncharted 2 filmic (Hable).
        uint32_t tonemapper = 2;
        float filmic_white = 11.2f;
        float filmic_exposure_bias = 2.0f;
        uint32_t agx_look = 0;
        bool bloom = true;
        float bloom_intensity = 0.04f;
        float bloom_radius = 1.0f;
        bool dither = true;
    } post;

    struct Exposure
    {
        // Auto exposure on the HDR scene color: 0 = the host meters its framebuffer, 1 = Source's
        // algorithm, 2 = center-weighted log histogram with adaptation in EV.
        uint32_t mode = 2;
        // Mode 2: the percentile window averaged by the metering, and the center weight.
        float low_percent = 50.0f;
        float high_percent = 95.0f;
        float center_weight = 0.5f;
        // Mode 2 adaptation: compensation in EV over middle grey and the rates (1/s) towards brighter
        // and darker views. min/max_exposure replace the host's exposure range when above 0. Below
        // dark_ev only dark_adaptation of the luminance drop is compensated, so dark places stay dark.
        float compensation = 0.0f;
        float speed_bright = 3.0f;
        float speed_dark = 1.0f;
        float min_exposure = 0.0f;
        float max_exposure = 0.0f;
        float dark_ev = -4.0f;
        float dark_adaptation = 0.5f;
        // Mode 1: Source's tone mapping algorithm (mat_tonemap_*, mat_exposure_center_region_*).
        float source_percent_target = 60.0f;
        float source_percent_bright_pixels = 2.0f;
        float source_min_avglum = 3.0f;
        float source_center_region_x = 0.9f;
        float source_center_region_y = 0.85f;
    } exposure;

    struct Taa
    {
        bool enabled = true;
        uint32_t history_filter = 1;
    } taa;

    struct RayTracing
    {
        float sun_cone_degrees = -1.0f; // below zero: the map's sun spread angle
        uint32_t sun_rays = 4;
        bool shadow_alpha_test = true;
        uint32_t alpha_layers = 4;
        uint32_t reflections = 0; // mirror reflections: 1 = traced, 2 = show only the traced ones
        uint32_t reflections_debug = 0;
    } rt;

    struct LocalShadows
    {
        uint32_t tile_budget = 64;
        bool fit = true;
        int only_light = -1; // debug: the only light that gets dynamic shadows (-1: all)
        uint32_t stats = 0;
        float quality = 1.0f;
    } local_shadows;

    bool indirect_draws = true;
    float hitch_ms = 0.0f; // report frames longer than this with their CPU sections (0: off)
};
