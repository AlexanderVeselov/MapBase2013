#pragma once

#include "../../core/world_partition.h"
#include "mathlib/mathlib.h"

#include <cstdint>
#include <string>
#include <vector>

struct MeshSourceRange
{
    uint32_t first_vertex = 0;
    uint32_t first_index = 0;
    uint32_t index_count = 0;
    uint32_t material_index = 0;
};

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
