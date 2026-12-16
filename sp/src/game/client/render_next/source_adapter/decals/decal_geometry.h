#pragma once

#include "../../core/render_types.h"

#include <cmath>
#include <cstdint>
#include <vector>

// Clipping helpers shared by BSP overlays and runtime decals. Both cut world triangles to a 2D
// region given in a projection of the surface, keeping the surface attributes (position, normal,
// lightmap coordinates) linearly interpolated along the cut.
struct DecalClipVertex
{
    Vertex vertex;
    float x = 0.0f;
    float y = 0.0f;
};

inline DecalClipVertex LerpDecalClipVertex(DecalClipVertex const& a, DecalClipVertex const& b, float t)
{
    DecalClipVertex result;
    result.vertex.pos = a.vertex.pos + (b.vertex.pos - a.vertex.pos) * t;
    result.vertex.normal = a.vertex.normal + (b.vertex.normal - a.vertex.normal) * t;
    for (int i = 0; i < 2; ++i)
    {
        result.vertex.uv[i] = a.vertex.uv[i] + (b.vertex.uv[i] - a.vertex.uv[i]) * t;
        result.vertex.lightmap_uv[i] = a.vertex.lightmap_uv[i] + (b.vertex.lightmap_uv[i] - a.vertex.lightmap_uv[i]) * t;
    }
    result.x = a.x + (b.x - a.x) * t;
    result.y = a.y + (b.y - a.y) * t;
    return result;
}

// Keeps the part of a convex polygon where nx * x + ny * y + d >= 0.
inline void ClipDecalPolygon(std::vector<DecalClipVertex>& polygon, float nx, float ny, float d,
    std::vector<DecalClipVertex>& scratch)
{
    scratch.clear();
    size_t const count = polygon.size();
    for (size_t i = 0; i < count; ++i)
    {
        DecalClipVertex const& a = polygon[i];
        DecalClipVertex const& b = polygon[(i + 1) % count];
        float da = nx * a.x + ny * a.y + d;
        float db = nx * b.x + ny * b.y + d;
        if (da >= 0.0f)
            scratch.push_back(a);
        if ((da >= 0.0f) != (db >= 0.0f))
            scratch.push_back(LerpDecalClipVertex(a, b, da / (da - db)));
    }
    polygon.swap(scratch);
}

// Appends a clipped polygon as a triangle fan; indices are relative to base_vertex.
inline void EmitDecalPolygon(std::vector<DecalClipVertex> const& polygon, uint32_t base_vertex,
    std::vector<Vertex>& out_vertices, std::vector<uint32_t>& out_indices)
{
    if (polygon.size() < 3)
        return;
    uint32_t first = static_cast<uint32_t>(out_vertices.size()) - base_vertex;
    for (DecalClipVertex const& v : polygon)
    {
        out_vertices.push_back(v.vertex);
        out_vertices.back().normal.NormalizeInPlace();
    }
    for (uint32_t i = 1; i + 1 < polygon.size(); ++i)
    {
        out_indices.push_back(first);
        out_indices.push_back(first + i);
        out_indices.push_back(first + i + 1);
    }
}

// Decals use the engine's texture space basis (R_DecalComputeBasis): S/T follow the optional
// s axis, otherwise floors align S to world X and walls align T to world down.
inline void ComputeDecalBasis(Vector const& surface_normal, Vector const* s_axis, Vector& out_s, Vector& out_t)
{
    constexpr float kSin45 = 0.70710678f;
    if (s_axis)
    {
        out_t = s_axis->Cross(surface_normal);
        if (out_t.LengthSqr() > 1e-6f)
        {
            out_s = surface_normal.Cross(out_t);
            out_s.NormalizeInPlace();
            out_t.NormalizeInPlace();
            return;
        }
    }
    if (std::fabs(surface_normal.z) > kSin45)
    {
        out_s.Init(1.0f, 0.0f, 0.0f);
        out_t = out_s.Cross(surface_normal);
        out_s = surface_normal.Cross(out_t);
    }
    else
    {
        out_t.Init(0.0f, 0.0f, -1.0f);
        out_s = surface_normal.Cross(out_t);
        out_t = out_s.Cross(surface_normal);
    }
    out_s.NormalizeInPlace();
    out_t.NormalizeInPlace();
}
