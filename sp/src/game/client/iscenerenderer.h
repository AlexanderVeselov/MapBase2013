//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: A renderer that draws the world and its models in place of the engine.
//
//===========================================================================//
#ifndef ISCENERENDERER_H
#define ISCENERENDERER_H
#ifdef _WIN32
#pragma once
#endif

class CViewSetup;
class Vector;
class CClientRenderablesList;
class IClientRenderable;
struct FlashlightState_t;

//-----------------------------------------------------------------------------
// Draws the world and the models of the main view, the 3D skybox and the water
// reflection into the render targets Source has bound. Source keeps everything
// else: the view setup, the entities the scene renderer leaves to it, the
// post-processing and the HUD.
//
// Install it with IViewRender::SetSceneRenderer before IViewRender::Init.
// CViewRender then calls Init, LevelInit, LevelShutdown and Shutdown.
//-----------------------------------------------------------------------------
abstract_class ISceneRenderer
{
public:
	virtual void	Init() = 0;
	// The last call: the scene renderer releases all its resources.
	virtual void	Shutdown() = 0;
	virtual void	LevelInit( const char *pMapName ) = 0;
	// Called before the engine loads the next map.
	virtual void	LevelShutdown() = 0;

	// Draws the main view's world and models. bPreserveBackground: Source has
	// already drawn the 3D skybox or cleared to the fog color. bDrawViewModels:
	// also draw the view models in front of the scene, with the view's viewmodel
	// field of view and z range, as CViewRender::DrawViewModels. Source then draws
	// only those it leaves to Source. It also draws the detail sprites of
	// pDetailLeaves, the leaves Source would draw them in, which Source then skips
	// in the main view. nWaterFlags (WaterFlags_t): Source would draw the water
	// surface, seen from above, with the reflection and refraction it drew this
	// frame; DrawsWaterSurface then says whether the scene renderer drew it. False
	// leaves the view to Source.
	enum WaterFlags_t
	{
		WATER_SURFACE = 1,
		WATER_REFLECTION = 2,
		WATER_REFRACTION = 4,
	};
	virtual bool	DrawMainView( const CViewSetup &view, float flFogMaxDensity, bool bPreserveBackground,
						bool bDrawViewModels, const CClientRenderablesList *pRenderables,
						const unsigned short *pDetailLeaves, int nDetailLeafCount, int nWaterFlags ) = 0;
	// True when the last main view drew the water surface. Source then draws it only
	// for its occlusion query, without writing color.
	virtual bool	DrawsWaterSurface() const = 0;
	// Draws the water reflection view. flClipZ: geometry below this height is
	// clipped (-FLT_MAX: none). pRenderables NULL: the world alone, without
	// entities or props (water without $reflectentities). False leaves the view to
	// Source.
	virtual bool	DrawReflectionView( const CViewSetup &view, float flClipZ, float flFogMaxDensity,
						const CClientRenderablesList *pRenderables ) = 0;
	// Draws the water refraction view seen from above the water, with the water's
	// fog volume set. flClipZ: geometry above this height is clipped (-FLT_MAX:
	// none). Pixels it draws nothing in keep the fog color. False leaves the view
	// to Source.
	virtual bool	DrawRefractionView( const CViewSetup &view, float flClipZ, float flFogMaxDensity,
						const CClientRenderablesList *pRenderables ) = 0;
	// Draws the 3D skybox view, with the 2D sky behind it, in the world of the
	// sky camera at vecSkyOrigin. view is CSkyboxView's, already scaled and moved
	// to the sky camera, with the skybox fog set. False leaves the view to Source.
	virtual bool	DrawSkyboxView( const CViewSetup &view, const Vector &vecSkyOrigin, float flFogMaxDensity,
						const CClientRenderablesList *pRenderables ) = 0;
	// True for the renderables it drew in the last view it drew, which Source skips.
	virtual bool	DrawsRenderable( const IClientRenderable *pRenderable ) const = 0;

	// True while it lights the world and its models with the player's flashlight.
	// Source then keeps its flashlight only for what it still draws, without shadows.
	virtual bool	OwnsFlashlight() const = 0;
	// The flashlight of this frame, from CFlashlightEffect.
	virtual void	SetFlashlight( const FlashlightState_t &state ) = 0;

	// True when this frame's post-processing already applied bloom, so Source must not.
	virtual bool	DrawsBloom() const = 0;

	enum AutoExposure_t
	{
		AUTO_EXPOSURE_NONE = 0,		// Source measures the frame itself
		AUTO_EXPOSURE_TARGET_RATIO,	// Source's target, as a factor of the current scale
		AUTO_EXPOSURE_EXPOSURE,		// the adapted exposure, to use as the scale
	};
	// Called by Source's tone mapping with its exposure range and current scale.
	virtual AutoExposure_t	UpdateAutoExposure( float flMinExposure, float flMaxExposure, float flCurrentExposure,
						float *pValue ) = 0;

	// After Source's screen space effects: shows a diagnostic view unmodified.
	virtual void	PresentDebugView() = 0;
};

#endif // ISCENERENDERER_H
