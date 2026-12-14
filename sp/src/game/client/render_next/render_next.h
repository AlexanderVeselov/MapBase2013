#pragma once

class CViewSetup;
class CClientRenderablesList;
class IClientRenderable;

class RenderNext
{
public:
    RenderNext() = default;
    virtual void Init() = 0;
    virtual void Shutdown() = 0;
    virtual void LoadLevel(char const* level_name) = 0;
    virtual bool RenderView(CViewSetup const& view_setup, float fog_max_density, bool flashlight_on,
        bool preserve_background, CClientRenderablesList const* renderables) = 0;
    virtual bool DrawsEntity(IClientRenderable const* renderable) const = 0;
    virtual void ReloadPipelines() = 0;
    virtual void PresentDebugView() {}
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
