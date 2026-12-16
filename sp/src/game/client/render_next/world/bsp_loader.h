#pragma once

#include "mathlib/mathlib.h"
#include "../backend/mirrored_buffer.h"
#include "../scene/world_partition.h"
#include "rt_lightmaps.h"
#include "../source_adapter/source_material_manager.h"
#include "../source_adapter/source_texture_manager.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <unordered_map>
#include <bitset>
#include <cstdint>
#include <string>
#include <vector>

struct RenderScene;

struct Vertex
{
    Vector pos;
    Vector normal;
    float uv[2];
    float lightmap_uv[2];
    float bone_weights[4] = {};
    uint32_t bone_indices[4] = {};
    float blend_weight = 0.0f;
    // Studio models: studiomdl's tangent S and binormal sign (w). w = 0 builds the frame from
    // texture-space derivatives in the pixel shader.
    float tangent[4] = {};
};

struct MeshSourceRange
{
    uint32_t first_vertex = 0;
    uint32_t first_index = 0;
    uint32_t index_count = 0;
    uint32_t material_index = 0;
};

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

bool RefreshLightmapAtlas(LightmapAtlas& atlas, bool has_sun_pair);
// Bake the shadow lightmap set of the loaded map again with 'rays' paths per sample, ignoring the
// cache and the autobake setting. The next RefreshLightmapAtlas bakes it and reloads the atlas.
void RequestLightmapRebake(int rays);

struct StaticPropInstance
{
    std::string model_name;
    Vector origin;
    QAngle angles;
    WorldPartition::Id world = 0;
    int skin = 0;
    int index = 0;
    unsigned char flags = 0;
    Vector lighting_origin;
};

struct BrushModelSourceRange
{
    int submodel_index = 0;
    uint32_t first_vertex = 0;
    uint32_t first_index = 0;
    uint32_t index_count = 0;
    uint32_t material_index = 0;
    uint32_t lightmap_index = 0;
};

// A world face that runtime decals can be projected onto. Its triangles live in the scene
// vertex/index buffers; indices are relative to first_vertex.
struct DecalSurface
{
    WorldPartition::Id world = 0;
    uint32_t first_vertex = 0;
    uint32_t first_index = 0;
    uint32_t index_count = 0;
    uint32_t lightmap_index = 0;
    // The BSP plane of the face, not flipped for faces on its back side: the engine builds the
    // decal basis from MSurf_Plane(surfID).normal as is.
    Vector normal;
    float plane_dist = 0.0f;
    Vector mins;
    Vector maxs;
    bool displacement = false;
};

// An infodecal that the server places at map load through IVEngineServer::StaticDecal.
struct BspStaticDecal
{
    std::string material_name;
    Vector origin;
};

struct BspDecalData
{
    std::vector<DecalSurface> surfaces;
    std::vector<BspStaticDecal> static_decals;
};

void LoadBsp(char const* filename, RenderScene& io_scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager, LightmapAtlas& out_lightmap_atlas,
    std::vector<BrushModelSourceRange>& out_brush_model_ranges, std::vector<StaticPropInstance>& out_static_props,
    BspDecalData& out_decal_data);
