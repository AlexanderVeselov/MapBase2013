#pragma once

class CViewSetup;
class CClientRenderablesList;
class IClientRenderable;

// The player's projected flashlight (FlashlightState_t), lit by RenderNext
// in place of Source's additive flashlight passes.
struct RenderNextFlashlight
{
    float world_to_texture[4][4]; // Source's flashlight matrix (column vectors) to [0,1] texture space and depth
    float origin[3];
    float forward[3], right[3], up[3];
    float tan_half_fov[2];        // horizontal, vertical
    float near_z, far_z;
    float attenuation[3];         // constant, linear, quadratic
    float color[3];
    float shadow_atten;           // r_flashlightshadowatten
    float shadow_filter;          // PCF disk radius in texture space (2 * m_flShadowFilterSize / resolution)
    bool shadows;
    char texture[260];            // spotlight cookie
};

class RenderNext
{
public:
    RenderNext() = default;
    virtual void Init() = 0;
    virtual void Shutdown() = 0;
    virtual void LoadLevel(char const* level_name) = 0;
    // Release the level's scene before the engine loads the next map: a 32-bit process cannot hold both.
    virtual void UnloadLevel() {}
    virtual bool RenderView(CViewSetup const& view_setup, float fog_max_density, bool flashlight_on,
        bool preserve_background, CClientRenderablesList const* renderables) = 0;
    // Source's water reflection view, into the render target it has bound. clip_z: geometry below
    // this height is clipped (-FLT_MAX: none). False leaves the view to Source.
    virtual bool RenderReflection(CViewSetup const& view_setup, float clip_z, float fog_max_density,
        CClientRenderablesList const* renderables)
    {
        (void)view_setup; (void)clip_z; (void)fog_max_density; (void)renderables;
        return false;
    }
    virtual bool DrawsEntity(IClientRenderable const* renderable) const = 0;
    virtual void ReloadPipelines() = 0;
    virtual void PresentDebugView() {}
    // True while RenderNext composites the main view and lights the flashlight on what it draws.
    // Source then keeps its flashlight only for what it still draws itself, without shadows.
    virtual bool OwnsFlashlight() const { return false; }
    // The flashlight of this frame, published by CFlashlightEffect.
    virtual void SetFlashlight(RenderNextFlashlight const& flashlight) { (void)flashlight; }
    // True when this frame's RenderNext post-processing applied bloom, so Source must not.
    virtual bool DrawsBloom() const { return false; }

    enum class AutoExposure
    {
        kNone,        // Source measures the frame itself
        kTargetRatio, // r_rendernext_autoexposure 1: Source's target as a factor of the current scale
        kExposure,    // r_rendernext_autoexposure 2: the adapted exposure to use as the scale
    };
    // Called once per frame by Source's tone mapping, with its exposure range and current scale.
    virtual AutoExposure UpdateAutoExposure(float min_exposure, float max_exposure, float current_exposure,
        float* value)
    {
        (void)min_exposure; (void)max_exposure; (void)current_exposure; (void)value;
        return AutoExposure::kNone;
    }
};

RenderNext* GetRenderNextInstance();
void DestroyRenderNextInstance();
