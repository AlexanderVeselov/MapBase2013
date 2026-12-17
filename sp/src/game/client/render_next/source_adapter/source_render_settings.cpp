#include "cbase.h"
#include "source_render_settings.h"
#include "../core/log.h"
#include "../core/render_scene.h"
#include "../core/render_settings.h"
#include "convar.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"

#include <algorithm>

// Also read by the BSP loader and the video options.
ConVar r_dynamic_shadows("r_dynamic_shadows", "0", FCVAR_ARCHIVE,
    "RenderNext: dynamic sun and local shadows (r_dynamic_shadows_local). Sun mode: "
    "1 = cascaded shadow maps, 2 = ray traced with RadeonRays (experimental).",
    true, 0.0f, true, 2.0f);

namespace
{
// Features.
ConVar r_rendernext_hdr("r_rendernext_hdr", "0", FCVAR_ARCHIVE,
    "RenderNext: render into a linear 16-bit float target and encode it in a post-processing pass "
    "(the new post-processing pipeline). 0 = 8-bit sRGB scene target, as Source.", true, 0.0f, true, 1.0f);
ConVar r_rendernext_taa("r_rendernext_taa", "1", FCVAR_ARCHIVE,
    "Enable RenderNext temporal anti-aliasing (sub-pixel projection jitter and history resolve).", true, 0.0f, true, 1.0f);
ConVar r_rendernext_world_partition("r_rendernext_world_partition", "1", 0,
    "Restrict RenderNext views, local lights and shadow casters to the camera's connected BSP world.");
ConVar r_dynamic_shadows_local_debug("r_dynamic_shadows_local_debug", "0", 0,
    "Display the RGB fraction blocked by local shadows (black = unchanged).");
ConVar r_dynamic_shadows_local("r_dynamic_shadows_local", "1", FCVAR_ARCHIVE,
    "Evaluate local BSP lights per pixel with static and dynamic shadow maps. Requires r_dynamic_shadows.");
ConVar r_rendernext_rt_reflections("r_rendernext_rt_reflections", "0", FCVAR_ARCHIVE,
    "RenderNext: replace the cubemap reflections of opaque surfaces with mirror rays traced with RadeonRays, "
    "shaded with static lighting (experimental). 2 = show only the traced reflections (purple: cubemap kept).",
    true, 0.0f, true, 2.0f);
ConVar r_rendernext_autoexposure("r_rendernext_autoexposure", "2", FCVAR_ARCHIVE,
    "RenderNext with r_rendernext_hdr 1 and mat_hdr_level 2: meter auto exposure on the HDR scene color. "
    "0 = Source's histogram of the 8-bit framebuffer, 1 = Source's algorithm on the HDR color, "
    "2 = modern: center-weighted log histogram, percentile window average, adaptation in EV.",
    true, 0.0f, true, 2.0f);

// Post-processing.
ConVar r_rendernext_tonemapper("r_rendernext_tonemapper", "2", FCVAR_ARCHIVE,
    "RenderNext with r_rendernext_hdr 1: 0 = clip like Source's 8-bit framebuffer, 1 = AgX, "
    "2 = Khronos PBR Neutral, 3 = ACES (Hill fit), 4 = Uncharted 2 filmic (Hable).", true, 0.0f, true, 4.0f);
ConVar r_rendernext_filmic_white("r_rendernext_filmic_white", "11.2", FCVAR_ARCHIVE,
    "RenderNext Uncharted 2 tone mapping: the linear value that maps to white.", true, 1.0f, true, 100.0f);
ConVar r_rendernext_filmic_exposure_bias("r_rendernext_filmic_exposure_bias", "2", FCVAR_ARCHIVE,
    "RenderNext Uncharted 2 tone mapping: exposure applied before the curve, whose toe darkens mid tones.",
    true, 0.1f, true, 16.0f);
ConVar r_rendernext_agx_look("r_rendernext_agx_look", "0", FCVAR_ARCHIVE,
    "RenderNext AgX look: 0 = base, 1 = punchy.", true, 0.0f, true, 1.0f);
ConVar r_rendernext_bloom("r_rendernext_bloom", "1", FCVAR_ARCHIVE,
    "RenderNext with r_rendernext_hdr 1: physically based bloom of the HDR color in place of Source's 8-bit bloom.",
    true, 0.0f, true, 1.0f);
ConVar r_rendernext_bloom_intensity("r_rendernext_bloom_intensity", "0.04", FCVAR_ARCHIVE,
    "RenderNext bloom: share of the light spread into the bloom at Source's bloom scale 1 "
    "(mat_bloomscale, env_tonemap_controller).", true, 0.0f, true, 1.0f);
ConVar r_rendernext_bloom_radius("r_rendernext_bloom_radius", "1", FCVAR_ARCHIVE,
    "RenderNext bloom: upsample filter radius in texels of each mip.", true, 0.25f, true, 4.0f);
ConVar r_rendernext_dither("r_rendernext_dither", "1", FCVAR_ARCHIVE,
    "RenderNext with r_rendernext_hdr 1: dither the 8-bit output against banding.", true, 0.0f, true, 1.0f);

// Auto exposure.
ConVar r_rendernext_exposure_compensation("r_rendernext_exposure_compensation", "0", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: exposure compensation in EV (stops) over middle grey.");
ConVar r_rendernext_exposure_speed_bright("r_rendernext_exposure_speed_bright", "3", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: adaptation rate (1/s) towards a brighter view (exposure going down).",
    true, 0.01f, false, 0.0f);
ConVar r_rendernext_exposure_speed_dark("r_rendernext_exposure_speed_dark", "1", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: adaptation rate (1/s) towards a darker view (exposure going up).",
    true, 0.01f, false, 0.0f);
ConVar r_rendernext_exposure_min("r_rendernext_exposure_min", "0", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: lowest exposure, in place of the map's env_tonemap_controller minimum. "
    "0 keeps the map's value. Physically scaled sunlight needs a wider range than Source's maps set.",
    true, 0.0f, false, 0.0f);
ConVar r_rendernext_exposure_max("r_rendernext_exposure_max", "0", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: highest exposure, in place of the map's env_tonemap_controller maximum. "
    "0 keeps the map's value.", true, 0.0f, false, 0.0f);
ConVar r_rendernext_exposure_dark_ev("r_rendernext_exposure_dark_ev", "-4", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: average scene log2 luminance below which views adapt only partly.");
ConVar r_rendernext_exposure_dark_adaptation("r_rendernext_exposure_dark_adaptation", "0.5", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: fraction of the luminance drop below r_rendernext_exposure_dark_ev that is "
    "compensated, so dark places stay dark. 1 = full adaptation.", true, 0.0f, true, 1.0f);
ConVar r_rendernext_exposure_low_percent("r_rendernext_exposure_low_percent", "50", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: the darkest percentage of the metered pixels, left out of the average.",
    true, 0.0f, true, 99.0f);
ConVar r_rendernext_exposure_high_percent("r_rendernext_exposure_high_percent", "95", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: the percentile above which the brightest pixels are left out of the average.",
    true, 1.0f, true, 100.0f);
ConVar r_rendernext_exposure_center_weight("r_rendernext_exposure_center_weight", "0.5", FCVAR_ARCHIVE,
    "RenderNext auto exposure 2: center-weighted metering. 0 = the whole view counts equally, 1 = the corners do not count.",
    true, 0.0f, true, 1.0f);

// Temporal anti-aliasing.
ConVar r_rendernext_taa_history_filter("r_rendernext_taa_history_filter", "1", FCVAR_ARCHIVE,
    "RenderNext TAA history resampling: 0 = bilinear (softens with motion), 1 = Catmull-Rom bicubic.",
    true, 0.0f, true, 1.0f);

// Ray tracing.
ConVar r_dynamic_shadows_rt_cone("r_dynamic_shadows_rt_cone", "-1", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: sun angular radius in degrees. -1 uses the map's light_environment SunSpreadAngle.");
ConVar r_dynamic_shadows_rt_rays("r_dynamic_shadows_rt_rays", "4", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: rays per pixel across the sun's disk (one when the sun is a point).", true, 1.0f, true, 64.0f);
ConVar r_dynamic_shadows_rt_alphatest("r_dynamic_shadows_rt_alphatest", "1", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: test alpha-tested casters against their texture alpha.", true, 0.0f, true, 1.0f);
ConVar r_rendernext_rt_reflections_debug("r_rendernext_rt_reflections_debug", "0", 0,
    "r_rendernext_rt_reflections: trace rays from the camera instead. 1 = show their shaded hits, "
    "2 = compare their hits with the rasterizer (green: same instance, yellow: same material only, "
    "red: other material, blue: miss). 3 = check the reflection hits' triangles against the instance table "
    "(green: consistent, yellow: instance not drawn, red: triangle outside its instance, purple: no such "
    "instance, blue: miss). 4 = the reflection hits' lighting (red: lightmap, green: vertex colors, "
    "blue: ambient cube, white: lighting data out of range).", true, 0.0f, true, 4.0f);
ConVar r_dynamic_shadows_rt_alpha_layers("r_dynamic_shadows_rt_alpha_layers", "4", FCVAR_ARCHIVE,
    "Ray traced shadows and reflections: transparent texels and surfaces not counted this frame a ray may "
    "pass (shadow rays still pending then count as shadowed, reflection rays keep the cubemap).",
    true, 1.0f, true, 16.0f);

// Local shadows.
ConVar r_dynamic_shadows_local_faces("r_dynamic_shadows_local_faces", "64", FCVAR_ARCHIVE,
    "Local shadow tile budget. A spot needs one tile, a point light one per cube face with shadow casters.",
    true, 6, true, RenderScene::kLocalTiles);
ConVar r_dynamic_shadows_local_fit("r_dynamic_shadows_local_fit", "1", FCVAR_ARCHIVE,
    "Aim each local shadow tile at its casters and narrow it to them (0: cover the whole face or cone).");
ConVar r_dynamic_shadows_local_only("r_dynamic_shadows_local_only", "-1", FCVAR_CHEAT,
    "Debug: give dynamic local shadows only to this WORLDLIGHT index (-1: all).");
ConVar r_dynamic_shadows_local_stats("r_dynamic_shadows_local_stats", "0", 0,
    "Report local shadow atlas occupancy and draws. 2 also lists every tile.");
ConVar r_dynamic_shadows_local_quality("r_dynamic_shadows_local_quality", "1", FCVAR_ARCHIVE,
    "Local shadow texels per screen pixel at the casters. Tiles are 128 to 2048 texels; when the 4096 atlas is "
    "full, all of them drop a size.", true, .125f, true, 4);

// Backend and diagnostics.
ConVar r_rendernext_indirect("r_rendernext_indirect", "1", FCVAR_NONE,
    "Batch adjacent RenderNext indexed draws using D3D12 ExecuteIndirect.");
ConVar r_rendernext_hitch_ms("r_rendernext_hitch_ms", "0", 0,
    "Report frames longer than this many milliseconds with the CPU time of each RenderNext section (0: off).");

uint32_t Unsigned(ConVar const& var)
{
    return uint32_t((std::max)(var.GetInt(), 0));
}

float SourceFloat(ConVarRef const& var, float fallback)
{
    return var.IsValid() ? var.GetFloat() : fallback;
}

void SourceLog(rn::LogLevel level, char const* message)
{
    switch (level)
    {
    case rn::LogLevel::kDeveloper: DevMsg("%s", message); break;
    case rn::LogLevel::kWarning: Warning("%s", message); break;
    default: Msg("%s", message); break;
    }
}
}

void ReadSourceRenderSettings(RenderSettings& out)
{
    auto& post = out.post;
    post.tonemapper = Unsigned(r_rendernext_tonemapper);
    post.filmic_white = r_rendernext_filmic_white.GetFloat();
    post.filmic_exposure_bias = r_rendernext_filmic_exposure_bias.GetFloat();
    post.agx_look = Unsigned(r_rendernext_agx_look);
    post.bloom = r_rendernext_bloom.GetBool();
    post.bloom_intensity = r_rendernext_bloom_intensity.GetFloat();
    post.bloom_radius = r_rendernext_bloom_radius.GetFloat();
    post.dither = r_rendernext_dither.GetBool();

    auto& exposure = out.exposure;
    exposure.low_percent = r_rendernext_exposure_low_percent.GetFloat();
    exposure.high_percent = r_rendernext_exposure_high_percent.GetFloat();
    exposure.center_weight = r_rendernext_exposure_center_weight.GetFloat();
    exposure.compensation = r_rendernext_exposure_compensation.GetFloat();
    exposure.speed_bright = r_rendernext_exposure_speed_bright.GetFloat();
    exposure.speed_dark = r_rendernext_exposure_speed_dark.GetFloat();
    exposure.min_exposure = r_rendernext_exposure_min.GetFloat();
    exposure.max_exposure = r_rendernext_exposure_max.GetFloat();
    exposure.dark_ev = r_rendernext_exposure_dark_ev.GetFloat();
    exposure.dark_adaptation = r_rendernext_exposure_dark_adaptation.GetFloat();
    // Source's tone mapping (viewpostprocess.cpp), for auto exposure 1.
    static ConVarRef percent_target("mat_tonemap_percent_target", true);
    static ConVarRef percent_bright_pixels("mat_tonemap_percent_bright_pixels", true);
    static ConVarRef min_avglum("mat_tonemap_min_avglum", true);
    static ConVarRef center_region_x("mat_exposure_center_region_x", true);
    static ConVarRef center_region_y("mat_exposure_center_region_y", true);
    exposure.source_percent_target = SourceFloat(percent_target, exposure.source_percent_target);
    exposure.source_percent_bright_pixels = SourceFloat(percent_bright_pixels, exposure.source_percent_bright_pixels);
    exposure.source_min_avglum = SourceFloat(min_avglum, exposure.source_min_avglum);
    exposure.source_center_region_x = SourceFloat(center_region_x, exposure.source_center_region_x);
    exposure.source_center_region_y = SourceFloat(center_region_y, exposure.source_center_region_y);

    out.taa.history_filter = Unsigned(r_rendernext_taa_history_filter);

    auto& rt = out.rt;
    rt.sun_cone_degrees = r_dynamic_shadows_rt_cone.GetFloat();
    rt.sun_rays = Unsigned(r_dynamic_shadows_rt_rays);
    rt.shadow_alpha_test = r_dynamic_shadows_rt_alphatest.GetBool();
    rt.alpha_layers = Unsigned(r_dynamic_shadows_rt_alpha_layers);
    rt.reflections_debug = Unsigned(r_rendernext_rt_reflections_debug);

    auto& local = out.local_shadows;
    local.tile_budget = Unsigned(r_dynamic_shadows_local_faces);
    local.fit = r_dynamic_shadows_local_fit.GetBool();
    local.only_light = r_dynamic_shadows_local_only.GetInt();
    local.stats = Unsigned(r_dynamic_shadows_local_stats);
    local.quality = r_dynamic_shadows_local_quality.GetFloat();

    out.hdr = r_rendernext_hdr.GetBool();
    out.taa.enabled = r_rendernext_taa.GetBool();
    out.world_partition = r_rendernext_world_partition.GetBool();
    out.shadows.sun = Unsigned(r_dynamic_shadows);
    out.shadows.local = r_dynamic_shadows_local.GetBool();
    out.shadows.local_debug = r_dynamic_shadows_local_debug.GetBool();
    out.rt.reflections = Unsigned(r_rendernext_rt_reflections);
    // RenderNext meters the HDR color only with Source's integer HDR and its dynamic tone mapping on.
    static ConVarRef mat_dynamic_tonemapping("mat_dynamic_tonemapping");
    bool const host_tonemapping = mat_dynamic_tonemapping.IsValid() && mat_dynamic_tonemapping.GetBool()
        && g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER;
    out.exposure.mode = host_tonemapping ? Unsigned(r_rendernext_autoexposure) : 0u;

    out.indirect_draws = r_rendernext_indirect.GetBool();
    out.hitch_ms = r_rendernext_hitch_ms.GetFloat();
}

void InstallSourceLog()
{
    rn::SetLogCallback(SourceLog);
}
