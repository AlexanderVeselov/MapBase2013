#ifndef RT_COMMON_HLSLI
#define RT_COMMON_HLSLI

// Shared by the passes around RadeonRays (RayTracingTask): sun shadows and reflections.

// RRRay
struct RrRay
{
    float3 origin;
    float min_t;
    float3 direction;
    float max_t;
};

// RRHit with RR_INTERSECT_QUERY_OUTPUT_FULL_HIT; inst_id is kRrMiss when nothing was hit.
struct RrHit
{
    float2 uv;
    uint inst_id;
    uint prim_id;
};

// RayTracingTask::Triangle: world space vertices, which RadeonRays also reads with a 16 byte stride,
// and the render instance and first index the triangle came from.
struct RtTriangle
{
    float3 v0;
    uint instance_index;
    float3 v1;
    uint first_index;
    float3 v2;
    uint flags;
};

static const uint kTriangleAlphaTest = 1;
static const uint kTriangleSky = 2;
// A world face: drawn as kColorOnly, it blocks the sun through the merged world shadow batch.
static const uint kTriangleWorldCaster = 4;

// RenderInstance::is_visible
static const uint kInstanceVisible = 1;
static const uint kInstanceShadowOnly = 2;
static const uint kInstanceColorOnly = 3;

// render_scene.vs InstanceData
struct SceneInstance
{
    float4 color;
    uint vertex_offset;
    uint index_offset;
    uint index_count;
    uint material_index;
    uint transform_index;
    uint local_cubemap;
    uint ambient_cube_offset;
    uint bone_offset;
    uint bone_count;
    uint is_visible;
    uint static_color_offset;
    uint lightmap_index;
    uint use_coverage;
    uint eyeball;
};

// bsp_loader.h Vertex
struct SceneVertex
{
    float3 position;
    float3 normal;
    float2 uv;
    float2 lightmap_uv;
    float4 bone_weights;
    uint4 bone_indices;
    float blend_weight;
    float4 tangent;
};

static const uint kRrMiss = 0xFFFFFFFF;

// Per ray state between intersection rounds.
static const uint kRayPending = 0;
static const uint kRayDone = 1;

// A reflection ray's surface hit: triangle, geometry (kHitNone, 0 static, 1 dynamic) and barycentrics.
static const uint kHitNone = 0xFFFFFFFF;

#endif
