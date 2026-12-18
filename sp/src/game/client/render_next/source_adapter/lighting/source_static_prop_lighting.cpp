#include "cbase.h"
#include "source_static_prop_lighting.h"

#include "../../core/render_scene.h"
#include "source_light_adapter.h"
#include "../models/source_model_manager.h"
#include "bspfile.h"
#include "rt_lightmaps.h"
#include "builddisp.h"
#include "collisionutils.h"
#include "engine/IEngineTrace.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystem.h"
#include "mathlib/anorms.h"
#include "worldsize.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace
{
template<typename T>
bool ReadWorldLump(uint8_t const* file_data, size_t file_size, lump_t const& lump, std::vector<T>& out)
{
    out.clear();
    if (lump.fileofs <= 0 || lump.filelen <= 0)
        return true;
    if (lump.filelen % static_cast<int>(sizeof(T)) != 0
        || static_cast<size_t>(lump.fileofs) + static_cast<size_t>(lump.filelen) > file_size)
        return false;
    out.resize(lump.filelen / sizeof(T));
    std::memcpy(out.data(), file_data + lump.fileofs, lump.filelen);
    return true;
}

Vector const s_axes[6] = {Vector(1, 0, 0), Vector(-1, 0, 0), Vector(0, 1, 0),
    Vector(0, -1, 0), Vector(0, 0, 1), Vector(0, 0, -1)};

// The MSurf flags light sampling looks at (engine Mod_LoadFaces).
enum FaceFlags : uint32_t
{
    kFaceSky = 1,     // SURFDRAW_SKY
    kFaceNoLight = 2, // SURFDRAW_NOLIGHT
    kFaceWater = 4,   // SURFDRAW_WATERSURFACE
    kFaceNode = 8,    // SURFDRAW_NODE
    kFaceDisp = 16,
};

struct WorldFace
{
    int plane = 0;
    int first_edge = 0;
    int num_edges = 0;
    int texinfo = 0;
    int light_offset = -1;
    int lightmap_mins[2] = {};
    int lightmap_extents[2] = {};
    uint8_t styles[MAXLIGHTMAPS] = {255, 255, 255, 255};
    uint32_t flags = 0;
    Vector reflectivity;
};

struct WorldLeaf
{
    int contents = 0;
    int cluster = -1;
    int flags = 0;
    int first_face = 0;
    int num_faces = 0;
    Vector center, half_diagonal;
    int first_ambient = 0;
    int ambient_count = 0;
};

struct AmbientSample
{
    Vector cube[6];
    uint8_t x = 128, y = 128, z = 128; // position as a fraction of the leaf bounds
};

// A light cache entry for dynamic models (lightcache_t): its static part is computed once.
struct DynamicCacheEntry
{
    Vector lighting_origin;
    std::vector<uint8_t> pvs;
    StaticPropLightingState precalc;     // after PrecalcLightingState
    std::vector<int> style_lights;       // lights whose style was flagged by AddStaticLighting
    uint64_t style_signature = ~0ull;
    StaticPropLightingState style_state; // ComputeLightStyles, for style_signature
};

struct DispSurface
{
    int face = -1;
    int row = 0; // vertices per side
    std::vector<Vector> positions;
    Vector mins, maxs;
};

struct LightingWorld
{
    bool loaded = false;
    std::vector<dplane_t> planes;
    std::vector<dnode_t> nodes;
    std::vector<WorldLeaf> leafs;
    std::vector<uint16_t> leaf_faces;
    std::vector<WorldFace> faces;
    std::vector<texinfo_t> texinfos;
    std::vector<dvertex_t> vertices;
    std::vector<dedge_t> edges;
    std::vector<int> surf_edges;
    std::vector<uint8_t> lighting;
    std::vector<DispSurface> disps;
    std::vector<uint8_t> visibility;
    std::vector<dworldlight_t> lights; // with the engine's load-time fixups
    std::vector<dworldlight_t> edited_lump; // the WORLDLIGHTS lump with the light editor's changes
    std::vector<AmbientSample> ambient_samples;
    // The BSP's leaf ambient lighting while a baked one (ApplyBakedLeafAmbient) replaces it:
    // its samples and each leaf's {first, count}.
    bool baked_ambient = false;
    std::vector<AmbientSample> bsp_ambient_samples;
    std::vector<std::pair<int, int>> bsp_ambient_leafs;
    // The engine's dynamic light cache: an entry's lighting origin comes from the first model
    // drawn in its cell, so entries are only created in draw order (ClaimDynamicModelLighting).
    std::unordered_map<uint64_t, DynamicCacheEntry> dynamic_cache;
    // Entries for models not drawn by Source yet, which must not claim a cell.
    std::unordered_map<uint64_t, DynamicCacheEntry> provisional_cache;
    int num_clusters = 0;
    bool hdr = false;
    // Light editor changes (EditWorldLight). Static prop base lighting records the count it saw.
    uint32_t edits = 0;
    int head_node = 0;
};

LightingWorld g_world;

float StyleValue(int style)
{
    return engine ? engine->LightStyleValue(style) : 1.0f;
}

// TexLightToLinear for one ColorRGBExp32 sample.
bool ReadLightSample(int offset, Vector& out)
{
    if (offset < 0 || static_cast<size_t>(offset) + 4 > g_world.lighting.size())
        return false;
    uint8_t const* sample = g_world.lighting.data() + offset;
    float scale = ldexpf(1.0f, static_cast<signed char>(sample[3])) / 255.0f;
    out.Init(sample[0] * scale, sample[1] * scale, sample[2] * scale);
    return true;
}

Vector const& FaceVertex(WorldFace const& face, int i)
{
    int surf_edge = g_world.surf_edges[face.first_edge + i];
    dedge_t const& edge = g_world.edges[surf_edge >= 0 ? surf_edge : -surf_edge];
    return g_world.vertices[surf_edge >= 0 ? edge.v[0] : edge.v[1]].point;
}

int PointLeaf(Vector const& point)
{
    if (g_world.nodes.empty())
        return 0;
    int node = g_world.head_node;
    while (node >= 0)
    {
        dnode_t const& n = g_world.nodes[node];
        dplane_t const& plane = g_world.planes[n.planenum];
        node = DotProduct(plane.normal, point) - plane.dist < 0.0f ? n.children[1] : n.children[0];
    }
    return -1 - node;
}

// CM_ClusterPVS.
std::vector<uint8_t> ClusterPVS(int cluster)
{
    int const row = (std::max)((g_world.num_clusters + 7) >> 3, 1);
    if (cluster < 0)
        return std::vector<uint8_t>(row, 0);
    if (cluster >= g_world.num_clusters || g_world.visibility.size() < 4 + size_t(cluster + 1) * 8)
        return std::vector<uint8_t>(row, 0xff);
    std::vector<uint8_t> out(row, 0);
    int32_t offset;
    std::memcpy(&offset, g_world.visibility.data() + 4 + cluster * 8 + DVIS_PVS * 4, 4);
    size_t in = static_cast<size_t>(offset);
    int o = 0;
    while (o < row && in < g_world.visibility.size())
    {
        uint8_t value = g_world.visibility[in];
        if (value)
        {
            out[o++] = value;
            ++in;
            continue;
        }
        int count = in + 1 < g_world.visibility.size() ? g_world.visibility[in + 1] : 0;
        in += 2;
        o = (std::min)(o + count, row);
    }
    return out;
}

bool ClusterVisible(std::vector<uint8_t> const& pvs, int cluster)
{
    return cluster >= 0 && (cluster >> 3) < int(pvs.size()) && (pvs[cluster >> 3] & (1 << (cluster & 7))) != 0;
}

// ---- R_LightVec (engine/gl_rlight.cpp), r_avglight 1, without light styles ---------------------

struct LightVecState
{
    Vector start;
    Vector delta;
    float hit_frac = 1.0f;
    int sky_face = -1;
    Vector color; // accumulates over every surface hit, as the engine's does
};

bool FindIntersectionAtSurface(int face_index, float f, LightVecState& state)
{
    WorldFace const& face = g_world.faces[face_index];
    if (face.flags & kFaceNoLight)
        return false;

    texinfo_t const& tex = g_world.texinfos[face.texinfo];
    Vector point = state.start + state.delta * f;
    float st[2];
    for (int j = 0; j < 2; ++j)
        st[j] = DotProduct(point, Vector(tex.lightmapVecsLuxelsPerWorldUnits[j][0],
            tex.lightmapVecsLuxelsPerWorldUnits[j][1], tex.lightmapVecsLuxelsPerWorldUnits[j][2]))
            + tex.lightmapVecsLuxelsPerWorldUnits[j][3];
    if (st[0] < face.lightmap_mins[0] || st[1] < face.lightmap_mins[1])
        return false;
    float ds = st[0] - face.lightmap_mins[0];
    float dt = st[1] - face.lightmap_mins[1];
    if (!face.lightmap_extents[0] && !face.lightmap_extents[1])
    {
        float light_maxs[2] = {float(face.lightmap_mins[0]), float(face.lightmap_mins[1])};
        for (int i = 0; i < face.num_edges; ++i)
        {
            Vector const& v = FaceVertex(face, i);
            for (int j = 0; j < 2; ++j)
            {
                float extent = DotProduct(v, Vector(tex.lightmapVecsLuxelsPerWorldUnits[j][0],
                    tex.lightmapVecsLuxelsPerWorldUnits[j][1], tex.lightmapVecsLuxelsPerWorldUnits[j][2]))
                    + tex.lightmapVecsLuxelsPerWorldUnits[j][3] - face.lightmap_mins[j];
                light_maxs[j] = (std::max)(light_maxs[j], extent);
            }
        }
        if (ds > light_maxs[0] || dt > light_maxs[1])
            return false;
    }
    else if (ds > face.lightmap_extents[0] || dt > face.lightmap_extents[1])
        return false;

    state.hit_frac = f;
    // ComputeLightmapColorFromAverage: the first style's average color precedes the samples.
    Vector average;
    if (face.styles[0] != 255 && ReadLightSample(face.light_offset - 4, average))
        state.color += average * StyleValue(face.styles[0]);
    return true;
}

int FindIntersectionSurfaceAtNode(dnode_t const& node, float t, LightVecState& state)
{
    for (int i = 0; i < node.numfaces; ++i)
    {
        int face_index = node.firstface + i;
        uint32_t flags = g_world.faces[face_index].flags;
        if (flags & kFaceSky)
        {
            state.sky_face = face_index;
            continue;
        }
        if (flags & kFaceWater)
            continue;
        if (FindIntersectionAtSurface(face_index, t, state))
            return face_index;
    }
    return -1;
}

int FindIntersectionSurfaceAtLeaf(WorldLeaf const& leaf, float start, float end, LightVecState& state)
{
    int closest = -1;
    for (int i = 0; i < leaf.num_faces; ++i)
    {
        int face_index = g_world.leaf_faces[leaf.first_face + i];
        WorldFace const& face = g_world.faces[face_index];
        // Node faces are found at their node; displacements are tested at the end.
        if (face.flags & (kFaceDisp | kFaceNode | kFaceWater))
            continue;
        dplane_t const& plane = g_world.planes[face.plane];
        if (DotProduct(plane.normal, state.delta) > 0.0f)
            continue;
        float start_dot = DotProduct(state.start, plane.normal);
        float delta_dot = DotProduct(state.delta, plane.normal);
        float front = start_dot + start * delta_dot - plane.dist;
        float back = start_dot + end * delta_dot - plane.dist;
        bool side = front < 0.0f;
        if ((back < 0.0f) == side)
            continue;
        float frac = front / (front - back);
        if (frac >= state.hit_frac)
            continue;
        float mid = start * (1.0f - frac) + end * frac;
        if (FindIntersectionAtSurface(face_index, mid, state))
            closest = face_index;
    }
    return closest;
}

int RecursiveLightPoint(int node_index, float start, float end, LightVecState& state)
{
    if (node_index < 0)
        return FindIntersectionSurfaceAtLeaf(g_world.leafs[-1 - node_index], start, end, state);

    dnode_t const& node = g_world.nodes[node_index];
    dplane_t const& plane = g_world.planes[node.planenum];
    float start_dot = DotProduct(state.start, plane.normal);
    float delta_dot = DotProduct(state.delta, plane.normal);
    float front = start_dot + start * delta_dot - plane.dist;
    float back = start_dot + end * delta_dot - plane.dist;
    int side = front < 0.0f ? 1 : 0;
    if ((back < 0.0f) == (side != 0))
        return RecursiveLightPoint(node.children[side], start, end, state);

    float frac = front / (front - back);
    float mid = start * (1.0f - frac) + end * frac;
    int face = RecursiveLightPoint(node.children[side], start, mid, state);
    if (face >= 0)
        return face;
    face = FindIntersectionSurfaceAtNode(node, mid, state);
    if (face >= 0)
        return face;
    return RecursiveLightPoint(node.children[!side], mid, end, state);
}

bool SegmentHitsBox(Vector const& start, Vector const& delta, float max_frac, Vector const& mins, Vector const& maxs)
{
    float t0 = 0.0f, t1 = max_frac;
    for (int axis = 0; axis < 3; ++axis)
    {
        if (fabsf(delta[axis]) < 1e-12f)
        {
            if (start[axis] < mins[axis] || start[axis] > maxs[axis])
                return false;
            continue;
        }
        float inv = 1.0f / delta[axis];
        float a = (mins[axis] - start[axis]) * inv;
        float b = (maxs[axis] - start[axis]) * inv;
        if (a > b)
            std::swap(a, b);
        t0 = (std::max)(t0, a);
        t1 = (std::min)(t1, b);
        if (t0 > t1)
            return false;
    }
    return true;
}

// R_LightVecDisplacementChain: the closest displacement triangle in front of the surface hit,
// sampled at its luxel (ComputeLightmapColor, first style).
int LightVecDisplacements(LightVecState& state)
{
    int hit_face = -1;
    for (DispSurface const& disp : g_world.disps)
    {
        if (!SegmentHitsBox(state.start, state.delta, state.hit_frac, disp.mins, disp.maxs))
            continue;
        int const n = disp.row - 1;
        for (int y = 0; y < n; ++y)
        {
            for (int x = 0; x < n; ++x)
            {
                int const corner[4][2] = {{x, y}, {x + 1, y}, {x + 1, y + 1}, {x, y + 1}};
                static int const tris[2][3] = {{0, 1, 2}, {0, 2, 3}};
                for (auto const& tri : tris)
                {
                    int const* c0 = corner[tri[0]];
                    int const* c1 = corner[tri[1]];
                    int const* c2 = corner[tri[2]];
                    Vector const& p0 = disp.positions[c0[1] * disp.row + c0[0]];
                    Vector e1 = disp.positions[c1[1] * disp.row + c1[0]] - p0;
                    Vector e2 = disp.positions[c2[1] * disp.row + c2[0]] - p0;
                    Vector p = CrossProduct(state.delta, e2);
                    float det = DotProduct(e1, p);
                    if (fabsf(det) < 1e-12f)
                        continue;
                    float inv_det = 1.0f / det;
                    Vector to_start = state.start - p0;
                    float u = DotProduct(to_start, p) * inv_det;
                    if (u < 0.0f || u > 1.0f)
                        continue;
                    Vector q = CrossProduct(to_start, e1);
                    float v = DotProduct(state.delta, q) * inv_det;
                    if (v < 0.0f || u + v > 1.0f)
                        continue;
                    float frac = DotProduct(e2, q) * inv_det;
                    if (frac < 0.0f || frac >= state.hit_frac)
                        continue;

                    // Displacement luxels span the grid evenly (as bsp_loader maps them).
                    float gx = c0[0] + u * (c1[0] - c0[0]) + v * (c2[0] - c0[0]);
                    float gy = c0[1] + u * (c1[1] - c0[1]) + v * (c2[1] - c0[1]);
                    WorldFace const& face = g_world.faces[disp.face];
                    int ds = (std::min)(static_cast<int>(gx / n * face.lightmap_extents[0]), face.lightmap_extents[0]);
                    int dt = (std::min)(static_cast<int>(gy / n * face.lightmap_extents[1]), face.lightmap_extents[1]);
                    state.hit_frac = frac;
                    hit_face = disp.face;
                    Vector sample;
                    if (face.styles[0] != 255
                        && ReadLightSample(face.light_offset + 4 * (dt * (face.lightmap_extents[0] + 1) + ds), sample))
                        state.color += sample * StyleValue(face.styles[0]);
                }
            }
        }
    }
    return hit_face;
}

// Returns the surface hit (a sky surface when only sky was crossed), or -1.
int LightVec(Vector const& start, Vector const& end, Vector& out_color)
{
    LightVecState state;
    state.start = start;
    state.delta = end - start;
    state.color.Init();
    int face = RecursiveLightPoint(g_world.head_node, 0.0f, 1.0f, state);
    int disp_face = LightVecDisplacements(state);
    if (disp_face >= 0)
        face = disp_face;
    out_color = state.color;
    if (face < 0)
        face = state.sky_face;
    return face;
}

// ComputeAmbientFromSphericalSamples with r_lightcache_numambientsamples 162.
void AmbientFromSphericalSamples(Vector const& start, Vector (&cube)[6])
{
    std::vector<dworldlight_t> const& lights = g_world.lights;
    dworldlight_t const* sky_ambient = nullptr;
    for (dworldlight_t const& light : lights)
    {
        if (light.type == emit_skyambient)
        {
            sky_ambient = &light;
            break;
        }
    }

    Vector samples[NUMVERTEXNORMALS];
    for (int i = 0; i < NUMVERTEXNORMALS; ++i)
    {
        int face = LightVec(start, start + g_anorms[i] * (COORD_EXTENT * 1.74f), samples[i]);
        if (face < 0)
            continue;
        // ComputeAmbientFromSurface
        if (g_world.faces[face].flags & kFaceSky)
        {
            if (sky_ambient)
                samples[i] = sky_ambient->intensity;
        }
        else
            samples[i] *= g_world.faces[face].reflectivity;
    }
    for (int j = 0; j < 6; ++j)
    {
        float total = 0.0f;
        cube[j].Init();
        for (int i = 0; i < NUMVERTEXNORMALS; ++i)
        {
            float c = DotProduct(g_anorms[i], s_axes[j]);
            if (c > 0.0f)
            {
                total += c;
                cube[j] += samples[i] * c;
            }
        }
        if (total > 0.0f)
            cube[j] *= 1.0f / total;
    }
}

// ---- engine/lightcache.cpp world light selection -----------------------------------------------

enum LightIntensityFlags
{
    kNoOcclusionCheck = 0x1,
    kIgnoreStyleValue = 0x8,
};

float WorldLightMin()
{
    static ConVarRef r_worldlightmin("r_worldlightmin");
    return r_worldlightmin.IsValid() ? r_worldlightmin.GetFloat() : 0.0002f;
}

// Engine_WorldLightDistanceFalloff with no radius check.
float DistanceFalloff(dworldlight_t const& light, Vector const& delta)
{
    switch (light.type)
    {
    case emit_surface:
        return InvRSquared(delta);
    case emit_quakelight:
        return (std::max)(light.linear_attn - delta.Length(), 0.0f);
    case emit_point:
    case emit_spotlight:
    {
        float dist2 = delta.LengthSqr();
        return 1.0f / (light.constant_attn + light.linear_attn * sqrtf(dist2) + light.quadratic_attn * dist2);
    }
    default:
        return 1.0f;
    }
}

// LightIntensityAndDirectionAtPointOld (world-only traces, LIGHT_NO_RADIUS_CHECK).
float LightIntensityAtPoint(dworldlight_t const& light, Vector const& mid, int flags, Vector& out_direction)
{
    CTraceFilterWorldOnly filter;
    if (light.type == emit_skylight)
    {
        out_direction.Init();
        Ray_t ray;
        ray.Init(mid, mid - light.normal * (COORD_EXTENT * 1.74f));
        trace_t trace;
        enginetrace->TraceRay(ray, MASK_OPAQUE, &filter, &trace);
        if (!(trace.surface.flags & SURF_SKY))
            return 0.0f;
        out_direction = -light.normal;
        return 1.0f;
    }
    if (light.type == emit_skyambient)
        return 0.0f;

    out_direction = light.origin - mid;
    float ratio = DistanceFalloff(light, out_direction);
    if (!(flags & kIgnoreStyleValue))
        ratio *= StyleValue(light.style);
    float intensity = (std::max)(light.intensity.x, (std::max)(light.intensity.y, light.intensity.z));
    if (light.type != emit_surface && intensity * ratio < WorldLightMin())
        return 0.0f;
    float dist = VectorNormalize(out_direction);
    if (flags & kNoOcclusionCheck)
        return ratio;

    Ray_t ray;
    ray.Init(mid, light.origin);
    trace_t trace;
    enginetrace->TraceRay(ray, MASK_OPAQUE, &filter, &trace);
    if ((1.0f - trace.fraction) * dist > 8.0f)
        return 0.0f;
    return ratio;
}

// LightIntensityAndDirectionInBox with r_oldlightselection 0.
float LightIntensityInBox(dworldlight_t const& light, Vector const& mid, Vector const& mins, Vector const& maxs,
    int flags, Vector& out_direction)
{
    switch (light.type)
    {
    case emit_spotlight:
    {
        float sphere_radius = (maxs - mid).Length();
        if ((light.origin - mid).Length() > sphere_radius + light.radius)
            return 0.0f;
        float angle = acosf(light.stopdot2);
        if (!IsSphereIntersectingCone(mid, sphere_radius, light.origin, light.normal, sinf(angle), light.stopdot2))
            return 0.0f;
    }
    // fall through to the radius check
    case emit_point:
        if (CalcSqrDistanceToAABB(mins, maxs, light.origin) > light.radius * light.radius)
            return 0.0f;
        break;
    case emit_surface:
    {
        float sphere_radius = (maxs - mid).Length();
        if ((light.origin - mid).Length() > sphere_radius + light.radius)
            return 0.0f;
        if (!IsSphereIntersectingCone(mid, sphere_radius, light.origin, light.normal, 1.0f, 0.0f))
            return 0.0f;
        break;
    }
    default:
        break;
    }
    return LightIntensityAtPoint(light, mid, flags, out_direction);
}

// Engine_WorldLightAngle( wl, wl->normal, direction, direction ): the surface normal is the
// light direction itself, so only the cone terms remain.
float WorldLightAngle(dworldlight_t const& light, Vector const& direction)
{
    float const dot = DotProduct(direction, direction);
    switch (light.type)
    {
    case emit_surface:
    {
        if (dot < 0.0f)
            return 0.0f;
        float dot2 = -DotProduct(direction, light.normal);
        return dot2 <= 0.1f / 10 ? 0.0f : dot * dot2;
    }
    case emit_point:
    case emit_quakelight:
        return (std::max)(dot, 0.0f);
    case emit_spotlight:
    {
        if (dot < 0.0f)
            return 0.0f;
        float dot2 = -DotProduct(direction, light.normal);
        if (dot2 <= light.stopdot2)
            return 0.0f;
        if (dot2 >= light.stopdot)
            return dot;
        float fringe = (dot2 - light.stopdot2) / (light.stopdot - light.stopdot2);
        return dot * ((light.exponent == 1.0f || light.exponent == 0.0f) ? fringe : powf(fringe, light.exponent));
    }
    case emit_skylight:
    {
        float dot2 = -DotProduct(direction, light.normal);
        return dot2 < 0.0f ? 0.0f : dot2;
    }
    default:
        return 1.0f;
    }
}

// ComputeLightcacheBounds: the 32x32x128 light cache cell around a point.
void LightcacheBounds(Vector const& origin, Vector& mins, Vector& maxs)
{
    static int const shift[3] = {5, 5, 7};
    for (int axis = 0; axis < 3; ++axis)
    {
        bool positive = origin[axis] >= 0.0f;
        int cell = static_cast<int>(fabsf(origin[axis])) >> shift[axis];
        mins[axis] = static_cast<float>((positive ? cell : -(cell + 1)) << shift[axis]);
        maxs[axis] = mins[axis] + static_cast<float>(1 << shift[axis]);
    }
}

Vector const s_grayscale(0.299f, 0.587f, 0.114f);

void AddWorldLightToLightCube(dworldlight_t const& light, Vector (&cube)[6], Vector const& direction, float ratio)
{
    if (ratio == 0.0f)
        return;
    for (int j = 0; j < 6; ++j)
    {
        float t = DotProduct(s_axes[j], direction);
        if (t > 0.0f)
            cube[j] += light.intensity * (ratio * t);
    }
}

int LeafFlagsAt(Vector const& point)
{
    int leaf = PointLeaf(point);
    return leaf >= 0 && leaf < int(g_world.leafs.size()) ? g_world.leafs[leaf].flags : 0;
}

// Emissive surfaces are baked completely (rtlight::RuntimeRadius): models keep them whole.
bool IsRuntimeLocalLight(dworldlight_t const& light)
{
    return !light.style && (light.type == emit_point || light.type == emit_spotlight);
}

// The share of a static local light that RenderNext lights per pixel at this
// distance (VradRuntimeWeight). Models keep the rest in their Source lighting.
// WORLDLIGHTS has no fade interval; the radius is then at most slightly larger.
float RuntimeLocalWeight(dworldlight_t const& light, Vector const& origin)
{
    float peak = (std::max)({light.intensity.x, light.intensity.y, light.intensity.z});
    float radius = rtlight::RuntimeRadius(light.type, peak, light.constant_attn, light.linear_attn,
        light.quadratic_attn, 0, 0, 0);
    return rtlight::RuntimeWeight(light.origin.DistTo(origin), radius);
}

// AddWorldLightToLightingState; a null pvs skips the visibility test (bIgnoreVis).
void AddWorldLightToLightingState(int light_index, StaticPropLightingState& state, Vector const& origin,
    std::vector<uint8_t> const* pvs, bool dynamic)
{
    std::vector<dworldlight_t> const& lights = g_world.lights;
    dworldlight_t const* light = &lights[light_index];
    if (light->type == emit_skylight && state.has_skylight)
        return;

    // FastRejectLightSource
    if (pvs)
    {
        if (light->type == emit_skylight)
        {
            if (!(LeafFlagsAt(origin) & (LEAF_FLAGS_SKY | LEAF_FLAGS_SKY2D)))
                return;
        }
        else if (!ClusterVisible(*pvs, light->cluster))
            return;
    }

    Vector mins, maxs, direction;
    LightcacheBounds(origin, mins, maxs);
    float ratio = LightIntensityInBox(*light, origin, mins, maxs, dynamic ? kNoOcclusionCheck : 0, direction);
    if (ratio <= 0.0f)
        return;
    if (light->type == emit_skylight)
        state.has_skylight = true;

    float angular = WorldLightAngle(*light, direction);
    float illum = ratio * DotProduct(light->intensity, s_grayscale);
    if (light->type == emit_surface || illum >= WorldLightMin())
    {
        static ConVarRef r_worldlights("r_worldlights");
        int const max_lights = (std::min)(StaticPropLightingState::kMaxLocalLights,
            r_worldlights.IsValid() ? r_worldlights.GetInt() : 4);
        if (state.num_local_lights < max_lights)
        {
            state.local_lights[state.num_local_lights] = light_index;
            state.illum[state.num_local_lights] = illum;
            ++state.num_local_lights;
            return;
        }

        // FindDarkestWorldLight: swap with the dimmest local light and fold that one instead.
        // Dynamic lighting always swaps, so the latest light stays local.
        int darkest = -1;
        float min_illum = dynamic ? 100000.0f : illum;
        for (int j = 0; j < state.num_local_lights; ++j)
        {
            if (state.illum[j] < min_illum)
            {
                min_illum = state.illum[j];
                darkest = j;
            }
        }
        if (darkest != -1)
        {
            std::swap(light_index, state.local_lights[darkest]);
            std::swap(illum, state.illum[darkest]);
            light = &lights[light_index];
            ratio = illum / DotProduct(light->intensity, s_grayscale);
            if (light->type == emit_skylight)
            {
                direction.Init();
                angular = 1.0f;
            }
            else
            {
                direction = light->origin - origin;
                VectorNormalize(direction);
                angular = WorldLightAngle(*light, direction);
            }
        }
    }

    AddWorldLightToLightCube(*light, state.cube, direction, ratio * angular);
    if (light->type == emit_skylight)
        AddWorldLightToLightCube(*light, state.sky_cube, direction, ratio * angular);
    else if (IsRuntimeLocalLight(*light))
        AddWorldLightToLightCube(*light, state.local_cube, direction, ratio * angular * RuntimeLocalWeight(*light, origin));
}

// ComputeLightRadius (engine/gl_drawlights.cpp).
float ComputeLightRadius(dworldlight_t const& light, bool hdr)
{
    float radius = light.radius;
    if (radius != 0.0f)
        return radius;
    // Designers usually halve HDR intensities; keep the cutoff consistent with LDR.
    float const min_light_value = hdr ? 0.03f * 0.5f : 0.03f;
    float const intensity = light.intensity.Length();
    if (light.quadratic_attn == 0.0f)
    {
        if (light.linear_attn == 0.0f)
            return 2000.0f;
        return (intensity / min_light_value - light.constant_attn) / light.linear_attn;
    }
    float const a = light.quadratic_attn;
    float const b = light.linear_attn;
    float const c = light.constant_attn - intensity / min_light_value;
    float const discrim = b * b - 4 * a * c;
    if (discrim < 0.0f)
        return 2000.0f;
    return (std::max)((-b + sqrtf(discrim)) / (2.0f * a), 0.0f);
}

// The fixups Mod_LoadWorldlights applies to the lump.
void FixUpWorldLight(dworldlight_t& light, bool hdr)
{
    {
        bool const no_attenuation = light.constant_attn == 0.0f && light.linear_attn == 0.0f
            && light.quadratic_attn == 0.0f;
        if (light.type == emit_spotlight)
        {
            if (no_attenuation)
                light.quadratic_attn = 1.0f;
            if (light.exponent == 0.0f)
                light.exponent = 1.0f;
        }
        else if (light.type == emit_point && no_attenuation)
            light.quadratic_attn = 1.0f;
        if (light.radius < 1.0f)
            light.radius = ComputeLightRadius(light, hdr);
    }
}

void LoadWorldLights(bool hdr)
{
    g_world.lights = GetSourceWorldLights();
    g_world.edited_lump = g_world.lights;
    for (dworldlight_t& light : g_world.lights)
        FixUpWorldLight(light, hdr);
}

void LoadDisplacements(uint8_t const* file_data, size_t file_size, dheader_t const& header,
    std::vector<dface_t> const& faces)
{
    std::vector<ddispinfo_t> dispinfos;
    std::vector<CDispVert> dispverts;
    if (!ReadWorldLump(file_data, file_size, header.lumps[LUMP_DISPINFO], dispinfos)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_DISP_VERTS], dispverts))
        return;

    for (size_t face_index = 0; face_index < faces.size(); ++face_index)
    {
        dface_t const& face = faces[face_index];
        if (face.dispinfo < 0 || face.dispinfo >= int(dispinfos.size()))
            continue;
        // Displacement faces never take part in the BSP walk.
        g_world.faces[face_index].flags |= kFaceDisp;
        ddispinfo_t const& info = dispinfos[face.dispinfo];
        // CDispCollTree::AABBTree_Ray: rays pass through displacements flagged SURF_NORAY_COLL
        // (minTess with the high bit set carries the flags) and non-opaque ones, such as the
        // translucent tree cards around outdoor maps.
        bool const no_ray_coll = (info.minTess & 0x80000000) && (info.minTess & CCoreDispInfo::SURF_NORAY_COLL);
        if (no_ray_coll || !(info.contents & MASK_OPAQUE))
            continue;
        int const row = (1 << info.power) + 1;
        if (face.numedges != 4 || info.power < MIN_MAP_DISP_POWER || info.power > MAX_MAP_DISP_POWER
            || info.m_iDispVertStart < 0 || info.m_iDispVertStart + row * row > int(dispverts.size()))
            continue;

        Vector points[4];
        for (int i = 0; i < 4; ++i)
            points[i] = FaceVertex(g_world.faces[face_index], i);
        int start = 0;
        float best = FLT_MAX;
        for (int i = 0; i < 4; ++i)
        {
            float d = (points[i] - info.startPosition).LengthSqr();
            if (d < best)
            {
                best = d;
                start = i;
            }
        }
        // Same corner order and bilinear layout as bsp_loader's displacement geometry.
        Vector const p00 = points[start];
        Vector const p01 = points[(start + 1) % 4];
        Vector const p10 = points[(start + 3) % 4];
        Vector const p11 = points[(start + 2) % 4];

        DispSurface disp;
        disp.face = int(face_index);
        disp.row = row;
        disp.positions.resize(row * row);
        disp.mins.Init(FLT_MAX, FLT_MAX, FLT_MAX);
        disp.maxs.Init(-FLT_MAX, -FLT_MAX, -FLT_MAX);
        for (int y = 0; y < row; ++y)
        {
            float t = float(y) / float(row - 1);
            for (int x = 0; x < row; ++x)
            {
                float s = float(x) / float(row - 1);
                Vector base = p00 * ((1.0f - s) * (1.0f - t)) + p01 * ((1.0f - s) * t) + p10 * (s * (1.0f - t))
                    + p11 * (s * t);
                CDispVert const& vert = dispverts[info.m_iDispVertStart + y * row + x];
                Vector position = base + vert.m_vVector * vert.m_flDist;
                disp.positions[y * row + x] = position;
                disp.mins = disp.mins.Min(position);
                disp.maxs = disp.maxs.Max(position);
            }
        }
        disp.mins -= Vector(1, 1, 1);
        disp.maxs += Vector(1, 1, 1);
        g_world.disps.push_back(std::move(disp));
    }
}
// ColorRGBExp32ToVector: unlike lightmap samples (TexLightToLinear) these are not divided by 255.
void ReadCompressedLightCube(uint8_t const* in, Vector (&cube)[6])
{
    for (int j = 0; j < 6; ++j)
    {
        uint8_t const* c = in + j * 4;
        float scale = ldexpf(1.0f, static_cast<signed char>(c[3]));
        cube[j].Init(c[0] * scale, c[1] * scale, c[2] * scale);
    }
}

constexpr size_t kAmbientSampleSize = 6 * 4 + 4;

// LUMP_LEAF_AMBIENT_INDEX and LUMP_LEAF_AMBIENT_LIGHTING.
void ReadLeafAmbientTable(uint8_t const* table, size_t table_count, uint8_t const* samples, size_t sample_count)
{
    g_world.ambient_samples.resize(sample_count);
    for (size_t i = 0; i < sample_count; ++i)
    {
        uint8_t const* in = samples + i * kAmbientSampleSize;
        ReadCompressedLightCube(in, g_world.ambient_samples[i].cube);
        g_world.ambient_samples[i].x = in[24];
        g_world.ambient_samples[i].y = in[25];
        g_world.ambient_samples[i].z = in[26];
    }
    for (size_t i = 0; i < table_count; ++i)
    {
        uint16_t count, first;
        std::memcpy(&count, table + i * 4, 2);
        std::memcpy(&first, table + i * 4 + 2, 2);
        g_world.leafs[i].ambient_count = count;
        g_world.leafs[i].first_ambient = first;
    }
}

// Mod_LoadLeafs: the per-leaf ambient samples dynamic models are lit with.
void LoadLeafAmbientLighting(uint8_t const* file_data, size_t file_size, dheader_t const& header, bool hdr)
{
    size_t const leaf_count = g_world.leafs.size();
    lump_t const& leaf_lump = header.lumps[LUMP_LEAFS];
    auto lump_data = [&](lump_t const& lump) -> uint8_t const*
    {
        if (lump.fileofs <= 0 || lump.filelen <= 0 || size_t(lump.fileofs) + size_t(lump.filelen) > file_size)
            return nullptr;
        return file_data + lump.fileofs;
    };
    auto one_sample_per_leaf = [&](auto const& cube_at)
    {
        g_world.ambient_samples.resize(leaf_count);
        for (size_t i = 0; i < leaf_count; ++i)
        {
            cube_at(i, g_world.ambient_samples[i].cube);
            g_world.leafs[i].first_ambient = int(i);
            g_world.leafs[i].ambient_count = 1;
        }
    };
    auto gray = [](size_t, Vector (&cube)[6]) { for (Vector& c : cube) c.Init(0.5f, 0.5f, 0.5f); };

    if (leaf_lump.version == 0)
    {
        uint8_t const* leafs = lump_data(leaf_lump);
        if (!leafs)
            return;
        one_sample_per_leaf([&](size_t i, Vector (&cube)[6])
        {
            ReadCompressedLightCube(leafs + i * sizeof(dleaf_version_0_t) + offsetof(dleaf_version_0_t, m_AmbientLighting),
                cube);
        });
        return;
    }

    bool const use_hdr = hdr && header.lumps[LUMP_LEAF_AMBIENT_LIGHTING_HDR].filelen > 0;
    lump_t const& samples_lump = header.lumps[use_hdr ? LUMP_LEAF_AMBIENT_LIGHTING_HDR : LUMP_LEAF_AMBIENT_LIGHTING];
    lump_t const& table_lump = header.lumps[use_hdr ? LUMP_LEAF_AMBIENT_INDEX_HDR : LUMP_LEAF_AMBIENT_INDEX];
    uint8_t const* samples = lump_data(samples_lump);
    uint8_t const* table = lump_data(table_lump);
    if (samples_lump.version != LUMP_LEAF_AMBIENT_LIGHTING_VERSION || !table)
    {
        // Older maps: one CompressedLightCube per leaf.
        size_t const cube_size = 6 * 4;
        if (samples && size_t(samples_lump.filelen) >= leaf_count * cube_size)
            one_sample_per_leaf([&](size_t i, Vector (&cube)[6]) { ReadCompressedLightCube(samples + i * cube_size, cube); });
        else
            one_sample_per_leaf(gray);
        return;
    }

    ReadLeafAmbientTable(table, (std::min)(size_t(table_lump.filelen) / 4, leaf_count),
        samples, samples ? size_t(samples_lump.filelen) / kAmbientSampleSize : 0);
}

// Mod_LeafAmbientColorAtPos
void LeafAmbientColorAtPos(Vector (&out)[6], Vector const& pos, int leaf_index)
{
    for (Vector& c : out)
        c.Init();
    if (leaf_index < 0 || leaf_index >= int(g_world.leafs.size()))
        return;
    WorldLeaf const* leaf = &g_world.leafs[leaf_index];
    if (!leaf->ambient_count && leaf->first_ambient)
    {
        // A solid leaf borrows the samples of a neighbor.
        leaf_index = leaf->first_ambient;
        if (leaf_index >= int(g_world.leafs.size()))
            return;
    }
    WorldLeaf const& ambient_leaf = g_world.leafs[leaf_index];
    int const count = ambient_leaf.ambient_count;
    if (count <= 0 || ambient_leaf.first_ambient + count > int(g_world.ambient_samples.size()))
        return;
    // The sample positions are fractions of the bounds of the leaf that was looked up.
    WorldLeaf const& bounds_leaf = g_world.leafs[leaf_index];
    float total = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        AmbientSample const& sample = g_world.ambient_samples[ambient_leaf.first_ambient + i];
        Vector sample_pos = bounds_leaf.center - bounds_leaf.half_diagonal;
        sample_pos.x += float(sample.x) * bounds_leaf.half_diagonal.x * (2.0f / 255.0f);
        sample_pos.y += float(sample.y) * bounds_leaf.half_diagonal.y * (2.0f / 255.0f);
        sample_pos.z += float(sample.z) * bounds_leaf.half_diagonal.z * (2.0f / 255.0f);
        float factor = 1.0f / ((sample_pos - pos).LengthSqr() + 1.0f);
        total += factor;
        for (int j = 0; j < 6; ++j)
            out[j] += sample.cube[j] * factor;
    }
    for (Vector& c : out)
        c *= 1.0f / total;
}

// CM_SnapPointToReferenceLeaf
void SnapPointToReferenceLeaf(Vector const& reference, float tolerance, Vector& snap)
{
    int node = g_world.head_node;
    while (node >= 0)
    {
        dnode_t const& n = g_world.nodes[node];
        dplane_t const& plane = g_world.planes[n.planenum];
        float d = DotProduct(plane.normal, reference) - plane.dist;
        float snap_dist = DotProduct(plane.normal, snap) - plane.dist;
        if (d < 0.0f)
        {
            node = n.children[1];
            if (snap_dist > 0.0f)
                snap -= plane.normal * (snap_dist + tolerance);
        }
        else
        {
            node = n.children[0];
            if (snap_dist < 0.0f)
                snap += plane.normal * (-snap_dist + tolerance);
        }
    }
}

// AdjustLightCacheOrigin (r_lightcachecenter 1): sample at the cache cell center when reachable.
Vector AdjustLightCacheOrigin(Vector const& origin, int origin_leaf)
{
    float const kSnapEpsilon = 0.5f;
    Vector mins, maxs;
    LightcacheBounds(origin, mins, maxs);
    Vector center = (mins + maxs) * 0.5f;

    CTraceFilterWorldOnly filter;
    trace_t trace;
    auto trace_to = [&](Vector const& end)
    {
        Ray_t ray;
        ray.Init(origin, end);
        enginetrace->TraceRay(ray, MASK_OPAQUE, &filter, &trace);
    };

    bool trace_to_center = true;
    int center_leaf = PointLeaf(center);
    if (center_leaf != origin_leaf)
    {
        if (center_leaf >= 0 && center_leaf < int(g_world.leafs.size())
            && (g_world.leafs[center_leaf].contents & MASK_OPAQUE))
            trace_to_center = false;
        else
            SnapPointToReferenceLeaf(origin, kSnapEpsilon, center);
    }
    if (trace_to_center)
    {
        trace_to(center);
        if (trace.startsolid)
            return origin;
        if (trace.fraction >= 1.0f)
            return center;
    }

    // The center is occluded: try the cell's x-y center at the origin's height.
    center.x = (mins.x + maxs.x) * 0.5f;
    center.y = (mins.y + maxs.y) * 0.5f;
    center.z = origin.z;
    SnapPointToReferenceLeaf(origin, kSnapEpsilon, center);
    trace_to(center);
    return trace.fraction < 1.0f ? origin : center;
}

// Appends a lighting state as the block the shaders read (R_StudioSetupLighting).
// CModelRender::StudioSetupLighting: with r_ambientboost (default 1), models flagged
// STUDIOHDR_FLAGS_AMBIENT_BOOST get a dim ambient cube scaled up when direct lights swamp it.
void ApplyAmbientBoost(StaticPropLightingState& state, Vector const& model_origin)
{
    if (state.num_local_lights <= 0)
        return;
    static ConVarRef r_ambientboost("r_ambientboost");
    static ConVarRef r_ambientmin("r_ambientmin");
    static ConVarRef r_ambientfraction("r_ambientfraction");
    if (r_ambientboost.IsValid() && !r_ambientboost.GetBool())
        return;
    float const ambient_min = r_ambientmin.IsValid() ? r_ambientmin.GetFloat() : 0.3f;
    float const ambient_fraction = r_ambientfraction.IsValid() ? r_ambientfraction.GetFloat() : 0.1f;

    Vector const lum_coeff(0.3f, 0.59f, 0.11f);
    float avg_cube_luminance = 0.0f;
    float max_cube_luminance = 0.0f;
    for (int i = 0; i < 6; ++i)
    {
        float const luminance = DotProduct(state.cube[i], lum_coeff);
        max_cube_luminance = (std::max)(max_cube_luminance, luminance);
        avg_cube_luminance += luminance;
    }
    avg_cube_luminance /= 6.0f;

    // Direct light reaching the model center, attenuated by distance only.
    float direct_light = 0.0f;
    for (int i = 0; i < state.num_local_lights; ++i)
    {
        dworldlight_t const& light = g_world.lights[state.local_lights[i]];
        Vector const delta = light.origin - model_origin;
        float const d2 = DotProduct(delta, delta);
        float const d = sqrtf(d2);
        float const denom = light.constant_attn + light.linear_attn * d + light.quadratic_attn * d2;
        float const atten = denom > 0.00001f ? 1.0f / denom : 1.0f;
        direct_light += DotProduct(light.intensity * atten, lum_coeff);
    }

    if (avg_cube_luminance < ambient_min && avg_cube_luminance < direct_light * ambient_fraction)
    {
        float const boost = (std::min)(direct_light * ambient_fraction / max_cube_luminance, 5.0f);
        for (int i = 0; i < 6; ++i)
        {
            state.cube[i] *= boost;
            state.sky_cube[i] *= boost;
            state.local_cube[i] *= boost;
        }
    }
}

uint32_t EmitLightingState(StaticPropLightingState state, Vector const& lighting_origin, Vector const& model_origin,
    bool ambient_boost, bool dynamic_lights, RenderScene& io_scene, bool leaf_ambient = false)
{
    if (dynamic_lights && engine)
    {
        for (int i = 0; i < 6; ++i)
        {
            Vector color;
            engine->ComputeDynamicLighting(lighting_origin, &s_axes[i], color);
            state.cube[i] += color;
        }
    }

    if (ambient_boost)
        ApplyAmbientBoost(state, model_origin);

    std::vector<dworldlight_t> const& lights = g_world.lights;
    // With shadow maps the sun is added by the shader (EvaluateShadowedModelLighting).
    bool const shadowed_sun = !io_scene.shadowmap_textures.empty();
    dworldlight_t const* selected[StaticPropLightingState::kMaxLocalLights];
    Vector colors[StaticPropLightingState::kMaxLocalLights];
    int count = 0;
    for (int i = 0; i < state.num_local_lights; ++i)
    {
        dworldlight_t const& light = lights[state.local_lights[i]];
        if (shadowed_sun && light.type == emit_skylight)
            continue;
        selected[count] = &light;
        // R_StudioSetupLighting applies the light style to local lights.
        colors[count] = light.intensity * StyleValue(light.style);
        ++count;
    }
    if (shadowed_sun)
    {
        for (int j = 0; j < 6; ++j)
            state.cube[j] = (state.cube[j] - state.sky_cube[j]).Max(vec3_origin);
    }
    uint32_t offset = AppendLightingBlock(state.cube, selected, colors, count, io_scene, state.has_skylight);
    if (io_scene.local_atlas)
    {
        // Preserve the Source block for RT reflection hits. The primary pass
        // uses a second block without the share of static lamps that the
        // pixel shader lights within their runtime radius.
        for (int j = 0; j < 6; ++j)
            state.cube[j] = (state.cube[j] - state.local_cube[j]).Max(vec3_origin);
        int keep = 0;
        for (int i = 0; i < count; ++i)
        {
            auto const& light = *selected[i];
            float rest = IsRuntimeLocalLight(light) ? 1 - RuntimeLocalWeight(light, lighting_origin) : 1;
            if (rest <= 0)
                continue;
            selected[keep] = selected[i];
            colors[keep++] = colors[i] * rest;
        }
        auto pixel = AppendLightingBlock(state.cube, selected, colors, keep, io_scene, state.has_skylight, false);
        // Offsets must stay relative when the static-prop cache replays this block.
        io_scene.ambient_cubes.Data()[offset+2].color[3] = float(pixel-offset);
        io_scene.ambient_cubes.Data()[offset+3].color[3] = leaf_ambient ? 1.f : 0.f;
    }
    return offset;
}

}

void ResetStaticPropLightingWorld()
{
    g_world = LightingWorld();
}

void LoadStaticPropLightingWorld(uint8_t const* file_data, size_t file_size, dheader_t const& header, bool hdr)
{
    g_world = LightingWorld();

    std::vector<dface_t> faces;
    std::vector<dmodel_t> models;
    std::vector<dtexdata_t> texdatas;
    std::vector<int> string_table;
    std::vector<char> string_data;
    bool const use_hdr_faces = hdr && header.lumps[LUMP_FACES_HDR].filelen > 0;
    if (!ReadWorldLump(file_data, file_size, header.lumps[use_hdr_faces ? LUMP_FACES_HDR : LUMP_FACES], faces)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_PLANES], g_world.planes)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_NODES], g_world.nodes)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_LEAFFACES], g_world.leaf_faces)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_TEXINFO], g_world.texinfos)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_TEXDATA], texdatas)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_TEXDATA_STRING_TABLE], string_table)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_TEXDATA_STRING_DATA], string_data)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_VERTEXES], g_world.vertices)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_EDGES], g_world.edges)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_SURFEDGES], g_world.surf_edges)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_MODELS], models)
        || !ReadWorldLump(file_data, file_size, header.lumps[LUMP_VISIBILITY], g_world.visibility)
        || models.empty() || g_world.nodes.empty() || g_world.texinfos.empty())
    {
        g_world = LightingWorld();
        return;
    }
    bool const use_hdr_lighting = hdr && header.lumps[LUMP_LIGHTING_HDR].filelen > 0;
    ReadWorldLump(file_data, file_size, header.lumps[use_hdr_lighting ? LUMP_LIGHTING_HDR : LUMP_LIGHTING],
        g_world.lighting);
    g_world.head_node = models[0].headnode;
    if (g_world.visibility.size() >= 4)
        std::memcpy(&g_world.num_clusters, g_world.visibility.data(), 4);

    // Leafs; version 0 still carries the ambient cube.
    lump_t const& leaf_lump = header.lumps[LUMP_LEAFS];
    size_t const leaf_size = leaf_lump.version == 0 ? sizeof(dleaf_version_0_t) : sizeof(dleaf_t);
    if (leaf_lump.fileofs > 0 && size_t(leaf_lump.fileofs) + size_t(leaf_lump.filelen) <= file_size)
    {
        size_t const count = size_t(leaf_lump.filelen) / leaf_size;
        g_world.leafs.resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            uint8_t const* in = file_data + leaf_lump.fileofs + i * leaf_size;
            dleaf_t leaf;
            std::memcpy(&leaf, in, sizeof(dleaf_t));
            uint16_t area_flags; // area:9, flags:7
            std::memcpy(&area_flags, in + offsetof(dleaf_t, cluster) + sizeof(short), sizeof(area_flags));
            WorldLeaf& out = g_world.leafs[i];
            out.contents = leaf.contents;
            out.cluster = leaf.cluster;
            out.flags = area_flags >> 9;
            out.first_face = leaf.firstleafface;
            out.num_faces = leaf.numleaffaces;
            Vector mins(leaf.mins[0], leaf.mins[1], leaf.mins[2]);
            Vector maxs(leaf.maxs[0], leaf.maxs[1], leaf.maxs[2]);
            out.center = (mins + maxs) * 0.5f;
            out.half_diagonal = maxs - out.center;
        }
    }
    if (g_world.leafs.empty())
    {
        g_world = LightingWorld();
        return;
    }
    LoadLeafAmbientLighting(file_data, file_size, header, hdr);

    std::vector<Vector> texdata_reflectivity(texdatas.size(), Vector(1, 1, 1));
    for (size_t i = 0; i < texdatas.size(); ++i)
    {
        texdata_reflectivity[i] = texdatas[i].reflectivity;
        int id = texdatas[i].nameStringTableID;
        if (id < 0 || id >= int(string_table.size()) || string_table[id] < 0 || string_table[id] >= int(string_data.size()))
            continue;
        IMaterial* material = materials
            ? materials->FindMaterial(string_data.data() + string_table[id], TEXTURE_GROUP_WORLD, false) : nullptr;
        if (material && !material->IsErrorMaterial())
            material->GetReflectivity(texdata_reflectivity[i]);
    }

    g_world.faces.resize(faces.size());
    for (size_t i = 0; i < faces.size(); ++i)
    {
        dface_t const& in = faces[i];
        WorldFace& out = g_world.faces[i];
        out.plane = in.planenum;
        out.first_edge = in.firstedge;
        out.num_edges = in.numedges;
        out.texinfo = (in.texinfo >= 0 && in.texinfo < int(g_world.texinfos.size())) ? in.texinfo : 0;
        out.light_offset = g_world.lighting.empty() ? -1 : in.lightofs;
        for (int j = 0; j < 2; ++j)
        {
            out.lightmap_mins[j] = in.m_LightmapTextureMinsInLuxels[j];
            out.lightmap_extents[j] = in.m_LightmapTextureSizeInLuxels[j];
        }
        // Mod_LoadSurfaceLightingV1: no samples means no styles.
        if (out.light_offset >= 0)
            std::memcpy(out.styles, in.styles, sizeof(out.styles));
        if (in.onNode)
            out.flags |= kFaceNode;
        if (!out.lightmap_extents[0] && !out.lightmap_extents[1] && out.light_offset < 0)
            out.flags |= kFaceNoLight;
        texinfo_t const& tex = g_world.texinfos[out.texinfo];
        if (tex.flags & SURF_NOLIGHT)
            out.flags |= kFaceNoLight;
        if (tex.flags & SURF_WARP)
            out.flags |= kFaceWater;
        if (tex.flags & SURF_SKY)
            out.flags |= kFaceSky;
        out.reflectivity = (tex.texdata >= 0 && tex.texdata < int(texdata_reflectivity.size()))
            ? texdata_reflectivity[tex.texdata] : Vector(1, 1, 1);
    }
    LoadDisplacements(file_data, file_size, header, faces);
    g_world.hdr = hdr;
    LoadWorldLights(hdr);
    g_world.loaded = true;
}

void EditWorldLight(uint32_t id, Vector const& origin, Vector const& direction, Vector const& intensity,
    Vector const& attenuation, float stopdot, float stopdot2, float exponent)
{
    std::vector<dworldlight_t> const& lump = GetSourceWorldLights();
    if (!g_world.loaded || lump.size() != g_world.lights.size())
        return;
    uint32_t style_zero = 0;
    for (size_t i = 0; i < lump.size(); ++i)
    {
        if (lump[i].style != 0 || ++style_zero != id)
            continue;
        // The edited entry as the lump would hold it, then the load-time fixups.
        dworldlight_t light = lump[i];
        light.origin = origin;
        light.normal = direction;
        light.intensity = intensity;
        light.constant_attn = attenuation.x;
        light.linear_attn = attenuation.y;
        light.quadratic_attn = attenuation.z;
        light.stopdot = stopdot;
        light.stopdot2 = stopdot2;
        light.exponent = exponent;
        // IsLeafAmbientSurfaceLight (leaf_ambient_lighting.cpp): a dim emissive surface is in the
        // leaf ambient lighting, not among the lights the cache selects.
        if (light.type == emit_surface)
        {
            float const peak = (std::max)({intensity.x, intensity.y, intensity.z});
            if (light.style == 0 && peak / (512.f * 512.f) < 0.005f)
                light.flags |= DWL_FLAGS_INAMBIENTCUBE;
            else
                light.flags &= ~DWL_FLAGS_INAMBIENTCUBE;
        }
        int const leaf = PointLeaf(origin);
        light.cluster = leaf >= 0 && leaf < int(g_world.leafs.size()) ? g_world.leafs[leaf].cluster : -1;
        if (i < g_world.edited_lump.size())
            g_world.edited_lump[i] = light;
        FixUpWorldLight(light, g_world.hdr);
        g_world.lights[i] = light;
        break;
    }
    g_world.dynamic_cache.clear();
    g_world.provisional_cache.clear();
    ++g_world.edits;
}

void EditSunLight(Vector const& direction, Vector const& intensity)
{
    if (!g_world.loaded)
        return;
    // The skylight RenderScene::lights[0] comes from (SourceLightAdapter::LoadWorldLights).
    for (size_t i = 0; i < g_world.lights.size(); ++i)
    {
        dworldlight_t& light = g_world.lights[i];
        if (light.type != emit_skylight || light.normal.LengthSqr() < 1e-10f)
            continue;
        light.normal = direction;
        light.intensity = intensity;
        if (i < g_world.edited_lump.size())
        {
            g_world.edited_lump[i].normal = direction;
            g_world.edited_lump[i].intensity = intensity;
        }
        break;
    }
    g_world.dynamic_cache.clear();
    g_world.provisional_cache.clear();
    ++g_world.edits;
}

bool GetSkyAmbient(Vector& out_intensity)
{
    for (dworldlight_t const& light : g_world.lights)
        if (light.type == emit_skyambient)
        {
            out_intensity = light.intensity;
            return true;
        }
    return false;
}

void EditSkyAmbient(Vector const& intensity)
{
    for (size_t i = 0; i < g_world.lights.size(); ++i)
    {
        if (g_world.lights[i].type != emit_skyambient)
            continue;
        g_world.lights[i].intensity = intensity;
        if (i < g_world.edited_lump.size())
            g_world.edited_lump[i].intensity = intensity;
        break;
    }
    g_world.dynamic_cache.clear();
    g_world.provisional_cache.clear();
    ++g_world.edits;
}

void ApplyBakedLeafAmbient(std::vector<uint8_t> const& payload)
{
    if (!g_world.loaded || (payload.empty() && !g_world.baked_ambient))
        return;
    if (!g_world.baked_ambient)
    {
        g_world.bsp_ambient_samples = g_world.ambient_samples;
        g_world.bsp_ambient_leafs.clear();
        for (WorldLeaf const& leaf : g_world.leafs)
            g_world.bsp_ambient_leafs.emplace_back(leaf.first_ambient, leaf.ambient_count);
    }
    uint32_t leaf_count = 0;
    if (payload.size() >= 4)
        std::memcpy(&leaf_count, payload.data(), 4);
    size_t const table = 4 + size_t(leaf_count) * 4;
    if (!payload.empty() && leaf_count == g_world.leafs.size() && table <= payload.size())
    {
        // rtlight::LoadAmbient checked the table against the samples.
        ReadLeafAmbientTable(payload.data() + 4, leaf_count, payload.data() + table,
            (payload.size() - table) / kAmbientSampleSize);
        g_world.baked_ambient = true;
        DevMsg("RenderNext: leaf ambient lighting from the bake, %u samples.\n",
            unsigned(g_world.ambient_samples.size()));
    }
    else
    {
        g_world.ambient_samples = g_world.bsp_ambient_samples;
        for (size_t i = 0; i < g_world.leafs.size() && i < g_world.bsp_ambient_leafs.size(); ++i)
        {
            g_world.leafs[i].first_ambient = g_world.bsp_ambient_leafs[i].first;
            g_world.leafs[i].ambient_count = g_world.bsp_ambient_leafs[i].second;
        }
        g_world.baked_ambient = false;
        DevMsg("RenderNext: leaf ambient lighting from the BSP.\n");
    }
    g_world.dynamic_cache.clear();
    g_world.provisional_cache.clear();
    ++g_world.edits;
}

bool GetEditedWorldLights(void const* lump, size_t lump_size, std::vector<dworldlight_t>& out)
{
    std::vector<dworldlight_t> const& source = GetSourceWorldLights();
    size_t const bytes = source.size() * sizeof(dworldlight_t);
    // The lump must be the one the edits were made to: another level, or the other HDR mode, is not.
    if (!g_world.loaded || source.empty() || g_world.edited_lump.size() != source.size() || lump_size != bytes
        || std::memcmp(lump, source.data(), bytes) != 0
        || std::memcmp(g_world.edited_lump.data(), source.data(), bytes) == 0)
        return false;
    out = g_world.edited_lump;
    return true;
}

uint32_t WorldLightEdits()
{
    return g_world.edits;
}

void ComputeStaticPropBaseLighting(Vector const& lighting_origin, Vector const& mins, Vector const& maxs,
    StaticPropBaseLighting& out_base)
{
    out_base = StaticPropBaseLighting();
    out_base.edits = g_world.edits;
    if (!g_world.loaded || !engine || !enginetrace)
        return;

    // ComputeStaticLightingForCacheEntry
    StaticPropLightingState& state = out_base.state;
    AmbientFromSphericalSamples(lighting_origin, state.cube);

    int const leaf = PointLeaf(lighting_origin);
    WorldLeaf const empty_leaf;
    WorldLeaf const& origin_leaf = leaf >= 0 && leaf < int(g_world.leafs.size()) ? g_world.leafs[leaf] : empty_leaf;
    std::vector<uint8_t> const pvs = ClusterPVS(origin_leaf.cluster);

    std::vector<dworldlight_t> const& lights = g_world.lights;
    for (int i = 0; i < int(lights.size()); ++i)
    {
        dworldlight_t const& light = lights[i];
        if (light.style == 0)
        {
            // AddStaticLighting
            AddWorldLightToLightingState(i, state, lighting_origin, &pvs, false);
            continue;
        }
        // BuildStaticLightingCacheLightStyleInfo: styled lights that may reach the prop's bounds.
        if (!ClusterVisible(pvs, light.cluster))
            continue;
        dworldlight_t unstyled = light;
        unstyled.style = 0;
        Vector unused;
        if (LightIntensityInBox(unstyled, lighting_origin, mins, maxs, kNoOcclusionCheck | kIgnoreStyleValue, unused) > 0.0f)
            out_base.style_lights.push_back(i);
    }
    out_base.valid = true;
}

uint32_t AppendStaticPropLighting(Vector const& lighting_origin, StaticPropBaseLighting const& base,
    bool ambient_boost, bool dynamic_lights, RenderScene& io_scene)
{
    StaticPropLightingState state = base.state;
    // AddLightStylesForStaticProp
    for (int light : base.style_lights)
        AddWorldLightToLightingState(light, state, lighting_origin, nullptr, false);

    return EmitLightingState(state, lighting_origin, lighting_origin, ambient_boost, dynamic_lights, io_scene);
}

namespace
{
// The light cache key: the 32x32x128 cell (OriginToCacheOrigin) and the leaf.
uint64_t DynamicCacheKey(Vector const& lighting_origin, int origin_leaf)
{
    uint64_t const x = uint32_t((int(lighting_origin.x) + 32768) >> 5) & 0xfff;
    uint64_t const y = uint32_t((int(lighting_origin.y) + 32768) >> 5) & 0xfff;
    uint64_t const z = uint32_t((int(lighting_origin.z) + 32768) >> 7) & 0x3ff;
    return (x << 52) | (y << 40) | (z << 30) | (uint64_t(uint32_t(origin_leaf)) & 0x3fffffff);
}

// LightcacheGetDynamic on a cache miss: AdjustLightCacheOrigin, ComputeStaticLightingForCacheEntry
// and PrecalcLightingState for the model that reached the cell first.
DynamicCacheEntry CreateDynamicCacheEntry(Vector const& lighting_origin, int origin_leaf)
{
    std::vector<dworldlight_t> const& lights = g_world.lights;
    DynamicCacheEntry entry;
    entry.lighting_origin = AdjustLightCacheOrigin(lighting_origin, origin_leaf);
    Vector const& origin = entry.lighting_origin;
    WorldLeaf const empty_leaf;
    WorldLeaf const& leaf = origin_leaf >= 0 && origin_leaf < int(g_world.leafs.size())
        ? g_world.leafs[origin_leaf] : empty_leaf;
    entry.pvs = ClusterPVS(leaf.cluster);

    // ComputeStaticLightingForCacheEntry: r_radiosity 4 lights dynamic models from the leaf.
    StaticPropLightingState stat;
    bool const added_leaf_ambient = origin_leaf >= 0;
    if (added_leaf_ambient)
        LeafAmbientColorAtPos(stat.cube, origin, origin_leaf);

    // AddStaticLighting
    uint64_t styles = 0;
    for (int i = 0; i < int(lights.size()); ++i)
    {
        dworldlight_t const& light = lights[i];
        // The leaf ambient already holds the emit_surface lights vrad put there.
        if (added_leaf_ambient && (light.flags & DWL_FLAGS_INAMBIENTCUBE))
            continue;
        if (light.style == 0)
        {
            AddWorldLightToLightingState(i, stat, origin, &entry.pvs, false);
            continue;
        }
        if (light.style >= 64 || (styles & (1ull << light.style)))
            continue;
        Vector mins, maxs, unused;
        LightcacheBounds(origin, mins, maxs);
        if (LightIntensityInBox(light, origin, mins, maxs, kNoOcclusionCheck | kIgnoreStyleValue, unused) > 0.0f)
            styles |= 1ull << light.style;
    }
    for (int i = 0; i < int(lights.size()); ++i)
        if (lights[i].style != 0 && lights[i].style < 64 && (styles & (1ull << lights[i].style)))
            entry.style_lights.push_back(i);

    // PrecalcLightingState: the static lights again, as dynamic ones.
    StaticPropLightingState& precalc = entry.precalc;
    for (int i = 0; i < stat.num_local_lights; ++i)
        AddWorldLightToLightingState(stat.local_lights[i], precalc, origin, &entry.pvs, true);
    precalc.has_skylight |= stat.has_skylight;
    for (int j = 0; j < 6; ++j)
    {
        precalc.cube[j] += stat.cube[j];
        precalc.sky_cube[j] += stat.sky_cube[j];
        precalc.local_cube[j] += stat.local_cube[j];
    }
    return entry;
}
} // namespace

void ClaimDynamicModelLighting(Vector const& lighting_origin)
{
    if (!g_world.loaded || !engine || !enginetrace)
        return;
    int const origin_leaf = PointLeaf(lighting_origin);
    uint64_t const key = DynamicCacheKey(lighting_origin, origin_leaf);
    if (g_world.dynamic_cache.find(key) == g_world.dynamic_cache.end())
        g_world.dynamic_cache.emplace(key, CreateDynamicCacheEntry(lighting_origin, origin_leaf));
}

bool AppendDynamicModelLighting(Vector const& lighting_origin, bool ambient_boost, bool dynamic_lights,
    RenderScene& io_scene, uint32_t& out_offset)
{
    if (!g_world.loaded || !engine || !enginetrace)
        return false;

    int const origin_leaf = PointLeaf(lighting_origin);
    uint64_t const key = DynamicCacheKey(lighting_origin, origin_leaf);
    auto found = g_world.dynamic_cache.find(key);
    if (found == g_world.dynamic_cache.end())
    {
        found = g_world.provisional_cache.find(key);
        if (found == g_world.provisional_cache.end())
            found = g_world.provisional_cache.emplace(key, CreateDynamicCacheEntry(lighting_origin, origin_leaf)).first;
    }

    std::vector<dworldlight_t> const& lights = g_world.lights;
    DynamicCacheEntry& entry = found->second;
    StaticPropLightingState state = entry.precalc;
    if (!entry.style_lights.empty())
    {
        // ComputeLightStyles, redone only when a style value it depends on changes.
        uint64_t signature = 14695981039346656037ull;
        for (int light : entry.style_lights)
        {
            float value = StyleValue(lights[light].style);
            uint32_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            signature = (signature ^ bits) * 1099511628211ull;
        }
        if (signature != entry.style_signature)
        {
            entry.style_state = StaticPropLightingState();
            for (int light : entry.style_lights)
                AddWorldLightToLightingState(light, entry.style_state, entry.lighting_origin, &entry.pvs, false);
            entry.style_signature = signature;
        }
        // AddLightingState
        StaticPropLightingState const& styled = entry.style_state;
        for (int i = 0; i < styled.num_local_lights; ++i)
            AddWorldLightToLightingState(styled.local_lights[i], state, entry.lighting_origin, &entry.pvs, true);
        for (int j = 0; j < 6; ++j)
        {
            state.cube[j] += styled.cube[j];
            state.sky_cube[j] += styled.sky_cube[j];
        }
    }

    out_offset = EmitLightingState(state, entry.lighting_origin, lighting_origin, ambient_boost, dynamic_lights, io_scene, origin_leaf >= 0);
    return true;
}
