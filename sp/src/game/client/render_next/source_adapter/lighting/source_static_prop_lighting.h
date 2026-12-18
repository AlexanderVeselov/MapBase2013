#pragma once

#include "mathlib/vector.h"

#include <cstddef>
#include <cstdint>
#include <vector>

struct RenderScene;
struct dheader_t;

// Lighting of static props without baked vertex colors, ported from the engine
// (engine/lightcache.cpp: CreateStaticLightingCache, ComputeStaticLightingForCacheEntry with
// r_radiosity 4, AddStaticLighting, AddLightStylesForStaticProp).
struct StaticPropLightingState
{
    static constexpr int kMaxLocalLights = 4;

    StaticPropLightingState()
    {
        // Vector does not initialize itself.
        for (int i = 0; i < 6; ++i)
        {
            cube[i].Init();
            sky_cube[i].Init();
            local_cube[i].Init();
        }
    }

    Vector cube[6];                    // LightingState_t::r_boxcolor
    int local_lights[kMaxLocalLights]; // world light indices
    float illum[kMaxLocalLights];      // LightingStateInfo_t::m_pIllum
    int num_local_lights = 0;
    bool has_skylight = false;
    // The skylight's share of the cube, so a shadow-mapped sun can take it out.
    Vector sky_cube[6];
    // Style-zero local lights folded into the cube after the Source selection limit.
    Vector local_cube[6];
};

struct StaticPropBaseLighting
{
    bool valid = false;
    StaticPropLightingState state; // the static part, computed once as the engine does
    std::vector<int> style_lights; // PropLightcache_t::m_LightStyleWorldLights
    uint32_t edits = 0;            // WorldLightEdits when computed
};

// Reads the world data R_LightVec needs from the BSP the world lights come from.
void LoadStaticPropLightingWorld(uint8_t const* file_data, size_t file_size, dheader_t const& header, bool hdr);
void ResetStaticPropLightingWorld();

// The light editor changed the style-zero local light with this LocalSource::id, the id-th
// style-zero entry of WORLDLIGHTS: models take its Source lighting from the edited light.
// Drops the cached dynamic model lighting; static prop base lighting older than
// WorldLightEdits must be computed again.
void EditWorldLight(uint32_t id, Vector const& origin, Vector const& direction, Vector const& intensity,
    Vector const& attenuation, float stopdot, float stopdot2, float exponent);
// The light editor changed the sun, RenderScene::lights[0]: models take its Source lighting from it.
void EditSunLight(Vector const& direction, Vector const& intensity);
uint32_t WorldLightEdits();

// The light_environment's ambient light (emit_skyambient). vrad_rt bakes it into the lightmaps and
// the models' leaf ambient lighting, so an edit shows after a bake.
bool GetSkyAmbient(Vector& out_intensity);
void EditSkyAmbient(Vector const& intensity);

// The leaf ambient lighting vrad_rt baked with the lightmaps (LightmapAtlas::leaf_ambient) replaces
// the BSP's for the models; an empty one brings the BSP's back. Like an edit, it makes the static
// prop base lighting older than WorldLightEdits.
void ApplyBakedLeafAmbient(std::vector<uint8_t> const& payload);

struct dworldlight_t;
// The WORLDLIGHTS lump with the light editor's changes, for vrad_rt to bake. False without changes,
// or when lump (the lump of the BSP about to be baked) is not the one the editor changed.
bool GetEditedWorldLights(void const* lump, size_t lump_size, std::vector<dworldlight_t>& out);

void ComputeStaticPropBaseLighting(Vector const& lighting_origin, Vector const& mins, Vector const& maxs,
    StaticPropBaseLighting& out_base);

// Adds the light styles at their current values (and active dynamic lights) and appends the
// lighting block (see AppendLightingBlock) for one prop.
uint32_t AppendStaticPropLighting(Vector const& lighting_origin, StaticPropBaseLighting const& base,
    bool ambient_boost, bool dynamic_lights, RenderScene& io_scene);

// Creates the light cache entry of a dynamic model Source is about to draw. LightcacheGetDynamic
// takes an entry's lighting origin from the first model that reaches its cell, so call this in
// Source's draw order; models not drawn yet get their lighting from a provisional entry.
void ClaimDynamicModelLighting(Vector const& lighting_origin);

// Lighting of a dynamic model at its lighting origin, ported from LightcacheGetDynamic: the light
// cache cell's leaf ambient samples plus its world lights. False when no world data is loaded.
bool AppendDynamicModelLighting(Vector const& lighting_origin, bool ambient_boost, bool dynamic_lights,
    RenderScene& io_scene, uint32_t& out_offset);
