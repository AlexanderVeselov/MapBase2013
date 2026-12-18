# RenderNext

RenderNext is a Direct3D 12 renderer for Source SDK 2013 single-player mods. It draws the
world and its models in place of the engine: BSP geometry, displacements, static and dynamic
props with facial flexes and eyes, the view model, detail sprites, decals, the 2D and 3D sky and
the water surface seen from above, with its reflection and refraction. On top of that it adds:

- cascaded and ray-traced sun shadows;
- per-pixel local lights with shadow maps;
- the player's flashlight;
- lightmaps it bakes itself on the GPU;
- temporal anti-aliasing;
- an HDR post-processing chain (tone mapping, bloom, auto exposure);
- experimental ray-traced reflections.

RenderNext lives in `client.dll` and does not change the engine. Source keeps the frame
structure: it sets up the views, draws the HUD and what RenderNext leaves to it (particles,
sprites, the water seen from below and other native effects), and presents the frame. RenderNext
draws into Source's own color and depth targets through Direct3D 9Ex / Direct3D 12 shared
resources, so Source's later passes depth-test against RenderNext's geometry.

## Requirements

- Windows 10 or later with a Direct3D 12 GPU.
- Source running on Direct3D 9Ex, the default on Windows. Do not launch with `-nod3d9ex`.
- `mat_queue_mode 0`. With the queued material system, Source draws the views itself.
- Integer HDR (`mat_hdr_level 2`) or LDR. Float HDR is not supported.
- Optional: a GPU with DXR 1.1 ray queries, for `bakemap` and the lightmap baker `vrad_rt`.

## Source layout

```
render_next/
  render_next.cpp/.h   RenderNext as Source's scene renderer (see "Integration"): turns Source's
                       views, settings and entities into the Renderer's inputs
  core/                The Renderer and its types without Source dependencies: settings, scene,
                       render graph, task contract, texture table and output target interfaces, logging
  backend/             GPU resources on GpuApi (D3D12): render targets, scene buffers, instanced draws
  tasks/               Render graph tasks: scene draws, sky, shadows, ray tracing, TAA,
                       post-processing, auto exposure
  source_adapter/      Everything that reads Source: BSP and lightmaps, materials and VTF textures,
                       models, decals, lights, the flashlight, console variables, and the DX9 interop
  shaders/             HLSL, compiled at run time with DXC
  editor/              The light editor: Dear ImGui in a VGUI popup, drawn with Source's material
                       system, and ImGuizmo (thirdparty/ImGuizmo)
```

Only `source_adapter/` and `render_next.cpp` include Source headers for engine data. The core,
backend and tasks reach Source only through the interfaces in `core/`: `RenderSettings`,
`TextureTable`, `OutputTarget` and the `rn::Log` callback.

The `Renderer` (`core/renderer.h`) owns the GPU scene, the render graphs and the camera history.
Each view, the host passes it plain data: a `ViewDesc` (matrices, camera basis, fog, exposure) and
the frame's `FrameInputs` (light styles, dynamic lights, flashlight). The host loads the level by
filling `Renderer::Scene()` directly.

## Building

Build with the CMake project in `sp/src`. The VPC project lists the files but does not link
RenderNext's dependencies.

1. Fetch the submodules: `git submodule update --init --recursive`. RenderNext uses
   `thirdparty/GpuApi` and `thirdparty/RadeonRays_SDK`.
2. Configure a 32-bit build:

   ```
   cmake -S sp/src -B sp/src/build -G "Visual Studio 18 2026" -A Win32 ^
       -DSOURCE_SDK_BUILD_GAME=ON -DSOURCE_SDK_RENDER_NEXT=ON ^
       -DSOURCE_SDK_COPY_GAME_DLLS=ON -DSOURCE_SDK_GAME_DLL_OUTPUT_DIR=<mod>/bin
   ```

   `SOURCE_SDK_RENDER_NEXT` is on by default. Turned off, the client builds without RenderNext
   and Source renders as usual.
3. Build the `client` target. Next to `client.dll`, the build places:
   - the DXC runtime: `dxcompiler.dll`, `dxil.dll`;
   - the x64 lightmap baker: `vrad_rt/` with `vrad_rt.exe`, its HLSL and its own DXC runtime.

   With `SOURCE_SDK_COPY_GAME_DLLS` it copies all of these to `<mod>/bin`.

Shaders are compiled at run time from `render_next/shaders` in the source tree the DLL was
built from: the path comes from `__FILE__`. A build moved to another machine needs that
directory at the same path.

## Integration

### The scene renderer interface

Source's view code knows RenderNext only as an `ISceneRenderer` (`game/client/iscenerenderer.h`).
`IViewRender` holds an optional one:

```cpp
virtual void            SetSceneRenderer( ISceneRenderer *pSceneRenderer ) = 0;
virtual ISceneRenderer *GetSceneRenderer() const = 0;
```

Without a scene renderer, every hook below is skipped and the client renders exactly as Source
does.

RenderNext is installed with one line in `CHLClient::Init` (`cdll_client_int.cpp`), after `view`
is set and before `view->Init()`:

```cpp
#ifdef SOURCE_SDK_RENDER_NEXT
#include "render_next/render_next.h"
#endif
...
	if ( !view )
	{
		view = ( IViewRender * )&g_DefaultViewRender;
	}

#ifdef SOURCE_SDK_RENDER_NEXT
	view->SetSceneRenderer( GetRenderNextSceneRenderer() );
#endif
	view->Init();
```

A mod that already has its own `CViewRender` subclass keeps it. The scene renderer is a pointer
the view holds, not a base class.

### Hooks in Source's client code

To bring RenderNext to another Source SDK 2013 code base, port these changes. They refer only
to `ISceneRenderer`.

| File | Change |
|---|---|
| `iscenerenderer.h` | The interface (new file). |
| `iviewrender.h` | `SetSceneRenderer` / `GetSceneRenderer`. |
| `viewrender.h` | `CViewRender::m_pSceneRenderer` and the accessors. `DrawOpaqueRenderables`, `DrawTranslucentRenderables` and `DrawTranslucentRenderablesNoWorld` take the scene renderer that drew the view, or `NULL`. |
| `view.cpp` | `CViewRender::Init`, `LevelInit`, `LevelShutdown` and `Shutdown` call the scene renderer's. |
| `viewrender.cpp`, `CBaseWorldView::DrawExecute` | For the main view and the water reflection and refraction seen from above the water, call `DrawMainView` / `DrawReflectionView` / `DrawRefractionView` before `DrawWorld`. The reflection of water without `$reflectentities` (no `DF_DRAW_ENTITITES`) passes no renderables: the world alone. On `true`, skip `DrawWorld`, draw only the water surface, and pass the scene renderer to the renderable passes. The main view passes the water surface it shows from above (`GetSceneRendererWaterFlags`); when `DrawsWaterSurface` says the scene renderer drew it, the surface is drawn again only for the occlusion query, without color writes. |
| `viewrender.cpp`, `CSkyboxView::DrawInternal` | For the main view's skybox (`SetForMainView`, not those of monitors or intros), when it draws the 2D sky, call `DrawSkyboxView` before `DrawWorld`. On `true`, skip `DrawWorld`, draw only the water surface, and pass the scene renderer to the renderable passes. |
| `viewrender.cpp`, renderable helpers | Skip the renderables for which `DrawsRenderable` returns `true`. |
| `viewrender.cpp`, `ViewDrawScene` and `CViewRender::DrawViewModels` | `ViewDrawScene` stores `ShouldDrawViewModel`, which the main view passes to `DrawMainView`. When it drew the main view, `DrawViewModels` drops the view models it drew from the lists and calls `C_BaseViewModel::FinishExternalDraw` for them. |
| `viewrender.cpp`, `DrawTranslucentRenderables` | When the scene renderer drew the main view, queue no detail props there: it drew them. `DrawMainView` gets the leaves whose detail props Source would draw. |
| `c_baseviewmodel.cpp`, `baseviewmodel_shared.h` | `FinishExternalDraw` (the bookkeeping of `DrawModel`) and `DrawsPlainModel` (not flipped or overridden). |
| `viewrender.cpp`, `CViewRender::RenderView` | Call `PresentDebugView` after `PerformScreenSpaceEffects`. |
| `viewrender.cpp`, water | `CSceneRendererWaterOcclusion`: an occlusion query on the main view's water surface skips the reflection while no water pixel is visible (`r_water_occlusion`). |
| `viewpostprocess.cpp` | `UpdateAutoExposure` in place of Source's histogram, `DrawsBloom` to skip Source's bloom, and `GetSourceBloomAmount()`, which RenderNext reads to match Source's bloom scale. |
| `flashlighteffect.cpp` | While `OwnsFlashlight` is `true`, pass the `FlashlightState_t` to `SetFlashlight` and turn off Source's flashlight shadows. |
| `cdll_client_int.cpp` | The install line above. |

### What `ISceneRenderer` is asked, and when

| Call | When |
|---|---|
| `Init` / `Shutdown` | From `CViewRender::Init` / `Shutdown`. RenderNext creates its D3D12 device in `Init` and destroys it in `Shutdown`, before the DLL unloads. |
| `LevelInit( map )` | Loads the BSP, builds the scene, the lightmaps and the shadow resources, and uploads the textures. |
| `LevelShutdown` | Releases the level before the engine loads the next one. A 32-bit process cannot hold both. |
| `DrawMainView` | Once per frame, in place of the engine's world draw, with the view models when Source would draw them. It also draws the detail sprites, and the water surface seen from above when it drew the reflection and refraction that surface uses this frame. `false` leaves the view to Source, for example while `r_rendernext 0`. |
| `DrawsWaterSurface` | After `DrawMainView`: whether it drew the water surface. |
| `DrawReflectionView` | For the water reflection view, before the main view. |
| `DrawRefractionView` | For the water refraction view seen from above the water, before the main view. |
| `DrawSkyboxView` | For the 3D skybox view, before the main view, which keeps it as its background. |
| `DrawsRenderable` | For each renderable of a view the scene renderer drew. |
| `UpdateAutoExposure`, `DrawsBloom` | From Source's tone mapping and bloom. |
| `OwnsFlashlight`, `SetFlashlight` | From `CFlashlightEffect` each frame while the flashlight is on. |
| `PresentDebugView` | After Source's screen space effects, for diagnostic views. |

## Running

The mod's `bin` needs `client.dll`, `dxcompiler.dll` and `dxil.dll`. `vrad_rt/` is needed only
for `bakemap`. RenderNext keeps its baked lightmaps in `<mod>/rendernext/lightmaps`. With them
vrad_rt bakes the leaf ambient lighting the models are lit with (`ApplyBakedLeafAmbient`), which
replaces the BSP's while those lightmaps are loaded.

Main console variables:

| Variable | Default | Effect |
|---|---|---|
| `r_rendernext` | 1 | 0 renders the view with Source, for comparison. |
| `r_rendernext_hdr` | 0 | 1: linear 16-bit scene color with RenderNext's post-processing. |
| `r_rendernext_tonemapper` | 2 | Tone mapping curve with `r_rendernext_hdr 1`. |
| `r_rendernext_autoexposure` | 2 | 0: Source's histogram, 1: Source's algorithm on the HDR color, 2: center-weighted metering with adaptation in EV. |
| `r_rendernext_taa` | 1 | Temporal anti-aliasing. |
| `r_dynamic_shadows` | 0 | 1: sun cascades and local shadows, 2: ray-traced sun shadows. |
| `r_dynamic_shadows_local` | 1 | Per-pixel local lights with shadow maps (needs `r_dynamic_shadows`). |
| `r_rendernext_rt_reflections` | 0 | Ray-traced mirror reflections (experimental). |
| `r_rendernext_water_reflection` | 1 | Draw the water reflection with RenderNext. |
| `r_rendernext_water_refraction` | 1 | Draw the water refraction seen from above the water with RenderNext. |
| `r_rendernext_water_surface` | 1 | Draw the water surface seen from above with RenderNext, when it also draws the water reflection and refraction. |
| `r_rendernext_3dsky` | 1 | Draw the 3D skybox with RenderNext. |
| `r_water_occlusion` | 1 | Skip the water reflection while no water pixel is visible. |
| `r_rendernext_hitch_ms` | 0 | Print the CPU sections of frames longer than this. |

Console commands:

- `bakemap <paths>` bakes this map's lightmaps again with `vrad_rt`, using the given number of
  indirect paths per sample, and reloads them.
- `reloadpipelines` recompiles the shaders.
- `rendernext_light_editor` opens or closes the light editor. Bind it to a key to close the editor
  with the same key. `rendernext_light_editor_select <number>` opens it with that light selected.

### Light editor

The editor lists the sun and the map's style zero `light` and `light_spot` entities, and shows the
lights in the view:
a dot in the light's color and the spotlight's cone. Emissive surfaces are baked completely, so the
editor leaves them out. Its window takes the colors and the Tahoma font of the VGUI scheme
(`SourceSchemeBase.res`).

- The top of the window switches the shadows between static (baked), dynamic (cascaded) and ray
  traced (`r_dynamic_shadows`), and the per-pixel local lights (`r_dynamic_shadows_local`).
- Click a light, or a row of the list, to select it.
- Drag the gizmo to move the light, or to turn a spotlight. W moves, E turns,
  Q switches between world and local axes. Snap steps the gizmo in units and degrees.
- The inspector edits the position, pitch and yaw, color, brightness, attenuation, and a spotlight's
  inner and outer angles and exponent. "Place at crosshair" moves the light in front of the surface
  under the crosshair, "Aim along view" points it where the camera looks.
- Hold the right mouse button outside the window to look and move; release it to edit again.
  Escape closes the editor.
- "Bake lightmaps" runs `bakemap` with the paths per sample set beside it. The bake includes the
  edits (below).

Edits change the per-pixel local lights, which show with `r_dynamic_shadows 1` and
`r_dynamic_shadows_local 1`, and the lighting Source selects for models. They are lost with the
level. After each edit the shadow maps task rebuilds the light's static data, one light per frame,
also for edits made while the per-pixel lights are off and again after the lightmaps are reloaded:

- It renders the light's depth cube again from the new position. The six faces draw the world's
  merged opaque batches (with the invisible casters), its alpha-tested faces and its sky faces, the
  geometry vrad_rt traces. `light_depth_cube.cs` converts them to FP16 axial depths, and the result
  replaces the baked cube in the light grid buffer. For the unedited lights on d1_canals_01 it
  matches the baked cube to a mean of 0.25 units or less, with under 0.01% of the texels more
  than 2% apart. A light inside a `func_detail` brush differs: vrad_rt traces the brush, whose faces
  VBSP removed.
- It reads the cube back and replaces the light's cells in the light grid (`UpdateLightGridCells`),
  with its runtime and grid radii, from the position the cube was rendered at. The client keeps a
  CPU copy of the grid and the depth records for this, and the buffer leaves room for eight times as
  many cells. Without room the light keeps its old cells and radii.
- It replaces the light's cached static prop projections, again once the radius is known.

The models' lighting follows the edit right away (`EditWorldLight`): their light cache entries and
the static props' base lighting are computed again with the edited light.

The part of the light beyond half its runtime radius, which vrad_rt bakes into the bounce layer,
and its bounce light stay where the light was baked until the lightmaps are baked again.

Lightmaps loaded or baked while there are edits come from a copy of the BSP whose WORLDLIGHTS lump
holds the edited lights and sun (`GetEditedWorldLights`). vrad_rt bakes that copy, and its hash keys
the cache, so the edited bake is kept apart from the map's own and the map's own loads again with
the next level load. Without a bake of the edits, a reload uses the map's own lightmaps. vrad_rt
finds a light's `_hardfalloff` distances by its position, so a moved light with a hard falloff is
baked without them. The models' leaf ambient lighting is baked from the edits too.

The sun is the `light_environment`'s direct light. Its inspector edits the pitch and yaw, color and
brightness, a rotation gizmo in front of the camera turns it, and "Sun where the view looks" puts it
where the camera looks. The world's per-pixel sun (with the no-sun lightmaps), its cascaded or
ray-traced shadows and the models' lighting (`EditSunLight`) follow the edit. Beyond the shadow
maps' range the world keeps the baked sun, and the sky light and the bounce stay as baked. Without
the sun's shadow maps (`r_dynamic_shadows 0`) only the models follow. The sun's inspector also edits
the `light_environment`'s ambient color and brightness; it is in the lightmaps and the models' leaf
ambient lighting, so the world and the models show it after "Bake lightmaps".

## Limitations

- `client.dll` is 32-bit, so the client's address space is limited to 4 GB. Large scene buffers
  live in GPU memory, but each level's CPU-side data must still fit.
- Source draws particles, sprites, the translucent world, the water seen from below, the HUD and
  VGUI with Direct3D 9, so the Direct3D 9 interop stays.
- Water on brush entities is left to Source. Water displacements and the water's `$basetexture`
  are not drawn yet.
- Model decals and the eye glint are not drawn yet.
- The engine's own world rendering is skipped, not replaced inside `engine.dll`. Engine features
  outside the client's views keep Source's rendering.
