#ifndef RT_SUN_COMMON_HLSLI
#define RT_SUN_COMMON_HLSLI

// r_dynamic_shadows 2: shared by the passes around RadeonRays (RtSunShadowsTask).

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

// RtSunShadowsTask::Triangle: world space vertices, which RadeonRays also reads with a 16 byte stride,
// plus what the alpha test needs.
struct RtTriangle
{
    float3 v0;
    uint material_index;
    float3 v1;
    uint vertex_offset;
    float3 v2;
    uint first_index;
};

static const uint kRrMiss = 0xFFFFFFFF;
static const uint kNoMaterial = 0xFFFFFFFF;
static const uint kSkyMaterial = 0xFFFFFFFE;

// Per ray state between intersection rounds.
static const uint kRayPending = 0;
static const uint kRayDone = 1;

#endif
