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
};

RenderNext* GetRenderNextInstance();
void DestroyRenderNextInstance();
