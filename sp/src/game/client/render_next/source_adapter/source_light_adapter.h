#pragma once

#include <vector>

struct RenderScene;
struct dworldlight_t;

class SourceLightAdapter
{
public:
    void LoadWorldLights(char const* level_name, RenderScene& io_scene) const;
};

// All BSP world lights of the current level (LDR or HDR lump, matching the engine).
std::vector<dworldlight_t> const& GetSourceWorldLights();
