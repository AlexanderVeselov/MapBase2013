#pragma once

#include "../render_scene.h"
#include "source_static_prop_lighting.h"

#include <unordered_map>
#include <vector>

class IClientRenderable;

struct SourceSceneBuildCache
{
    std::vector<SceneTransform> static_transforms;
    std::vector<StaticPropInstance> pending_props;
    struct PropRange
    {
        uint32_t first, end;
        Vector lighting_origin;
        Vector bounds_min, bounds_max;
        bool ambient_lit; // no VHV: lit by an ambient cube and local lights
        bool ambient_boost; // STUDIOHDR_FLAGS_AMBIENT_BOOST
        // Last lighting block (see AppendAmbientCube) and the light state it was built for.
        std::vector<AmbientCubeColorData> lighting;
        uint64_t lighting_signature = 0;
        StaticPropBaseLighting base_lighting; // computed when the prop is first drawn
    };
    std::unordered_map<IClientRenderable*, PropRange> props;
    std::vector<RenderInstance> static_instances;
    std::vector<uint32_t> disabled_grate_instances;
    std::vector<BrushModelSourceRange> brush_model_ranges;
};
