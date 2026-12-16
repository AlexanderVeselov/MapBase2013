#pragma once

#include "world_partition.h"
#include "mathlib/vector.h"

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct FaceLightmap
{
    uint32_t styles = UINT32_MAX;
    uint32_t samples_per_style = 1;
    float direction_stride = 0.0f;
    float style_stride = 0.0f;
    // LDR faces with animated styles are packed by the engine after the styles are summed,
    // so the shader applies the 8-bit lightmap transfer to the sum.
    uint32_t ldr_transfer = 0;
};

struct LocalSource
{
    Vector origin, direction;
    float radius, outer, peak;
    uint32_t type, id;
    Vector intensity, attenuation;
    float inner, exponent;
    uint32_t in_ambient;
    WorldPartition::Id world = 0;
};

struct LightmapAtlas
{
    std::string source_path;
    uint64_t source_hash = 0;
    int requested_mode = 0;
    bool autobake_requested = false;
    bool hdr = false;
    static constexpr uint32_t kStyleCount = 255;
    int width = 1;
    int height = 1;
    std::vector<uint16_t> pixels;  // released after the upload, see pixel_count
    size_t pixel_count = 0;
    bool layers_uploaded = false;  // the load uploaded each layer as it was packed
    std::vector<uint16_t> no_sun_pixels;
    std::vector<uint16_t> bounce_pixels;
    std::vector<uint32_t> static_depths;
    Vector world_min, world_max;
    std::vector<LocalSource> local_sources;
    uint32_t world_light_count = 0;
    std::bitset<kStyleCount> styles;
};
