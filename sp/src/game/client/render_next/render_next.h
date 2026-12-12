#pragma once

class CViewSetup;
class IClientRenderable;

class RenderNext
{
public:
    RenderNext() = default;
    virtual void Init() = 0;
    virtual void Shutdown() = 0;
    virtual void LoadLevel(char const* level_name) = 0;
    virtual bool RenderView(CViewSetup const& view_setup, float fog_max_density, bool flashlight_on) = 0;
    virtual bool DrawsEntity(IClientRenderable const* renderable) const = 0;
    virtual void ReloadPipelines() = 0;
};

RenderNext* GetRenderNextInstance();
