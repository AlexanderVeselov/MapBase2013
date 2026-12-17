#pragma once

#include "../../core/world_partition.h"

#include <cstdint>
#include <vector>

struct RenderScene;
struct RuntimeLight;
struct dworldlight_t;

class SourceLightAdapter
{
public:
    // The engine's dynamic light limit (MAX_DLIGHTS).
    static constexpr uint32_t kMaxDynamicLights = 32;

    void LoadWorldLights(char const* level_name, RenderScene& io_scene) const;
    // The engine's current value of each light style the scene's lightmaps use; 0 for the others.
    void GetLightStyleValues(RenderScene const& scene, float* out_values, uint32_t count) const;
    // The engine's active dynamic lights (muzzle flashes, explosions) in the given world, at most
    // kMaxDynamicLights. Returns the count written.
    uint32_t GetDynamicLights(RenderScene const& scene, WorldPartition::Id world, RuntimeLight* out_lights) const;
};

// All BSP world lights of the current level (LDR or HDR lump, matching the engine).
std::vector<dworldlight_t> const& GetSourceWorldLights();
