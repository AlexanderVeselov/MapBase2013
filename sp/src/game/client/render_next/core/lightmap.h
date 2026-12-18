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

// A style-zero local light of the baked lighting. The shaders read the type with these values.
struct LocalSource
{
    static constexpr uint32_t kSurface = 0; // emissive surface: a 90 degree spotlight
    static constexpr uint32_t kPoint = 1;
    static constexpr uint32_t kSpot = 2;    // spotlight with penumbra

    Vector origin, direction;
    float radius, outer, peak;
    uint32_t type, id;
    Vector intensity, attenuation;
    float inner, exponent;
    uint32_t in_ambient;
    WorldPartition::Id world = 0;
    // Distance within which the light is evaluated per pixel; beyond it the baked bounce holds it.
    // Mirrors VradRuntimeRadius (vrad_light.hlsli). Set by the host with static_depths.
    float runtime_radius = 0.0f;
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
    // Per-light depth cubes, uint32 words. Record zero references the bounce layer; records
    // 1..world_light_count follow the style-zero world lights by LocalSource::id. Each record is
    // kStaticDepthRecordWords words: {offset, edge, fade_start, fade_end, cap}, the last three
    // floats. Word 2 of record zero is the light count. Six faces of edge x edge texels follow at
    // offset, two positive FP16 axial depths per word.
    static constexpr uint32_t kStaticDepthRecordWords = 5;
    std::vector<uint32_t> static_depths;
    // The leaf ambient lighting baked with these lightmaps (rtlight::Mode::Ambient payload), which
    // models are lit with in place of the BSP's. Empty with the BSP's lightmaps.
    std::vector<uint8_t> leaf_ambient;
    Vector world_min, world_max;
    std::vector<LocalSource> local_sources;
    uint32_t world_light_count = 0;
    std::bitset<kStyleCount> styles;
};
