#pragma once

class ISceneRenderer;

// RenderNext as the scene renderer of CViewRender: view->SetSceneRenderer(GetRenderNextSceneRenderer()).
ISceneRenderer* GetRenderNextSceneRenderer();
