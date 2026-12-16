#pragma once

#include "bsp/bsp_types.h"
#include "../core/render_types.h"
#include "lighting/source_static_prop_lighting.h"

#include <unordered_map>
#include <vector>

class IClientRenderable;

struct SourceSceneBuildCache
{
    uint32_t static_transform_count = 0;
    uint32_t static_lighting_count = 0;
    std::vector<int> prop_light_styles;
    uint64_t lighting_signature = 0;
    uint64_t lighting_generation = 0;
    uint64_t frame = 0;
    std::vector<StaticPropInstance> pending_props;
    struct PropRange
    {
        uint32_t first, end;
        Vector lighting_origin;
        Vector bounds_min, bounds_max;
        bool ambient_lit; // no VHV: lit by an ambient cube and local lights
        bool ambient_boost; // STUDIOHDR_FLAGS_AMBIENT_BOOST
        bool no_shadow, grate;
        uint64_t last_seen = 0;
        uint64_t lighting_generation = 0;
        uint32_t lighting_offset = RenderInstance::kInvalidAmbientCubeOffset;
        StaticPropBaseLighting base_lighting; // computed when the prop is first drawn
    };
    std::unordered_map<IClientRenderable const*, PropRange> props;
    // Node addresses in props stay valid until the entire scene cache is reset.
    std::vector<PropRange*> active_props;
    std::vector<PropRange*> grates;
    bool grate_shadows = false;
    std::vector<uint32_t> baked_color_offsets;
    std::vector<BrushModelSourceRange> brush_model_ranges;
};
