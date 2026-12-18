#include "bsp.h"
#include "bspflags.h"
#include "source_disp_mesh.h"
#include <array>
#include <iostream>

namespace bake
{
namespace
{
struct Vertex
{
    Vec p, uv, n, base;
};
using Tri = std::array<int, 3>;
struct Node { int plane, children[2]; uint8_t other[20]; };

Vec BaseUV(Vec p, Texture const* tex, MaterialLibrary const& materials, uint32_t material)
{
    if (!tex || !material) return {};
    auto address = materials.entries.at(material).base.texture;
    if (!address) return {};
    // RenderNext uses the current material mapping dimensions, including
    // replacements installed after VBSP wrote the texdata lump.
    auto coord = [&](Axis const& a) { return Dot(p,a.dir) + a.offset; };
    return {coord(tex->uv[0])/materials.pixels[address], coord(tex->uv[1])/materials.pixels[address+1], 0};
}

void AddTriangle(Scene& scene, Vec a, Vec b, Vec c, Vec normal, bool sky, uint32_t material,
    Vec u, Vec v, Vec w)
{
    Vec area = Cross(b-a,c-a);
    float area2 = Dot(area,area);
    if (area2 < 1e-12f) return;
    Vec n = Normal(area);
    if (Dot(n,normal) < 0) n = n * (-1);
    float density = std::sqrt(std::abs(Cross(v-u,w-u).z) / std::sqrt(area2));
    scene.vertices.insert(scene.vertices.end(), {a,b,c});
    scene.surfaces.push_back({n, sky, u,v,w,material,density});
}

// Use the world model's solid brushes, including invisible occluders. Clipping
// each side by its neighbouring half-spaces also excludes player clips and water.
bool BuildBrushes(Bsp const& bsp, Scene& scene, Model const& world, std::vector<Plane> const& planes,
    std::vector<Texture> const& textures)
{
    struct Brush { int first, count, contents; };
    struct Side { uint16_t plane; int16_t texture, disp, bevel; };
    auto brushes = bsp.Read<Brush>(Brushes);
    if (brushes.empty())
        return false;
    auto sides = bsp.Read<Side>(BrushSides);
    auto nodes = bsp.Read<Node>(Nodes);
    auto leaves = bsp.Read<uint8_t>(Leaves);
    auto indices = bsp.Read<uint16_t>(LeafBrushes);
    size_t stride = bsp.header.lumps[Leaves].version == 0 ? 56 : 32;
    std::vector<bool> used(brushes.size()), visited(nodes.size());
    std::vector<int> stack{world.head};
    while (!stack.empty())
    {
        int n = stack.back();
        stack.pop_back();
        if (n >= 0)
        {
            if (visited.at(n)) continue;
            visited[n] = true;
            for (int child : nodes[n].children)
                stack.push_back(child);
            continue;
        }
        size_t offset = size_t(~n) * stride + 24;
        uint16_t range[2];
        Check(offset + sizeof(range) <= leaves.size(), "Invalid leaf brush range");
        std::memcpy(range, leaves.data() + offset, sizeof(range));
        for (int j = 0; j < range[1]; ++j)
            used.at(indices.at(range[0] + j)) = true;
    }

    for (size_t id = 0; id < brushes.size(); ++id)
    {
        auto [first, count, contents] = brushes[id];
        if (!used[id] || !(contents & MASK_OPAQUE)) continue;
        Check(first >= 0 && count >= 0 && size_t(first) + count <= sides.size(), "Invalid brush sides");
        for (int i = first; i < first + count; ++i)
        {
            auto side = sides[i];
            if (side.bevel || side.disp > 0) continue;
            auto tex = side.texture >= 0 ? &textures.at(side.texture) : nullptr;
            auto [role,material] = tex ? scene.materials.bindings.at(side.texture) : SurfaceBinding{};
            if (role == SurfaceRole::Sky || role == SurfaceRole::Ignore) continue;
            // Use the visible polygons for cutouts, including grate/window contents.
            if (scene.materials.entries.at(material).cutoff >= 0) continue;
            auto plane = planes.at(side.plane);
            Vec n = plane.normal, c = n * plane.distance;
            Vec u = Normal(Cross(n, std::abs(n.z) < .9f ? Vec{0,0,1} : Vec{1,0,0})) * 65536.f;
            Vec v = Cross(n, u);
            std::vector<Vec> poly{c-u-v, c+u-v, c+u+v, c-u+v}, clipped;
            for (int j = first; j < first + count && poly.size() >= 3; ++j)
            {
                if (i == j || sides[j].bevel) continue;
                auto p = planes.at(sides[j].plane);
                clipped.clear();
                Vec a = poly.back();
                float da = Dot(a, p.normal) - p.distance;
                for (Vec b : poly)
                {
                    float db = Dot(b, p.normal) - p.distance;
                    if ((da > 0) != (db > 0))
                        clipped.push_back(a + (b-a) * (da / (da-db)));
                    if (db <= 0) clipped.push_back(b);
                    a = b;
                    da = db;
                }
                poly.swap(clipped);
            }
            for (size_t j = 2; j < poly.size(); ++j)
            {
                Vec a = poly[0], b = poly[j-1], c = poly[j];
                auto uv = [&](Vec p) { return BaseUV(p,tex,scene.materials,material); };
                AddTriangle(scene,a,b,c,n,false,material,uv(a),uv(b),uv(c));
            }
        }
    }
    return !scene.surfaces.empty();
}

struct Mesh
{
    std::vector<Vertex> vertices;
    std::vector<Tri> triangles;
};

Mesh Displace(Mesh const& base, Disp const& d, std::vector<DispVertex> const& offsets, Face const& f, Vec normal)
{
    Check(d.power >= 2 && d.power <= 4 && base.vertices.size() == 4 && d.vertex >= 0, "Invalid displacement");
    int n = 1 << d.power;
    int start = 0;
    float nearest = INFINITY;
    for (int i = 0; i < 4; ++i)
    {
        Vec delta = base.vertices[i].p - d.start;
        if (Dot(delta, delta) < nearest)
        {
            nearest = Dot(delta, delta);
            start = i;
        }
    }
    auto corner = [&](int i) -> Vertex const& { return base.vertices[(start + i) % 4]; };
    Mesh mesh;
    for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x)
        {
            float s = float(x) / n, t = float(y) / n;
            // Grid X runs from the start corner to its predecessor in the winding.
            auto bilerp = [&](Vec Vertex::*field) {
                Vec a = corner(0).*field * (1-s) + corner(3).*field * s;
                Vec b = corner(1).*field * (1-s) + corner(2).*field * s;
                return a * (1-t) + b * t;
            };
            auto& offset = offsets.at(d.vertex + mesh.vertices.size());
            Vec p = bilerp(&Vertex::p) + offset.direction * offset.distance;
            Vec baseUV = bilerp(&Vertex::base);
            baseUV.z = std::clamp(offset.alpha/255.f,0.f,1.f);
            mesh.vertices.push_back({p, {s * f.size[0], t * f.size[1], 0}, {}, baseUV});
        }
    TessellateSourceDisplacement(d.power, d.allowed,
        [&](int a, int b, int c)
        {
            auto& v = mesh.vertices;
            Vec cross = Cross(v[b].p - v[a].p, v[c].p - v[a].p);
            if (Dot(cross, normal) < 0)
                cross = cross * (-1);
            for (int i : {a, b, c})
                v[i].n = v[i].n + cross;
            mesh.triangles.push_back({a, b, c});
        });
    for (auto& v : mesh.vertices)
        v.n = Dot(v.n, v.n) > 0 ? Normal(v.n) : normal;
    return mesh;
}

// VRAD's PairEdges: faces sharing a vertex are smoothing neighbours when their normals are within
// 45 degrees, or by smoothing groups when either face has any. Displacements smooth with every
// neighbour, and other faces ignore displacement neighbours. Each face vertex gets the normalized
// sum of its own and its neighbours' normals there.
constexpr uint32_t kHardEdge = 0xff000000;
constexpr float kSmoothingThreshold = 0.7071067f;  // cos(45 degrees)

struct Smoothing
{
    std::vector<std::vector<uint32_t>> neighbors;
    std::vector<std::vector<Vec>> vertexNormals;  // per face edge, at the edge's first vertex
    std::vector<std::vector<Vec>> points;         // face winding
    std::vector<Vec> centroids, normals;
};

Smoothing PairEdges(std::vector<Face> const& faces, std::vector<Vec> const& vertices, std::vector<Edge> const& edges,
    std::vector<int> const& surfEdges, std::vector<Plane> const& planes)
{
    Smoothing out;
    size_t const count = faces.size();
    out.neighbors.resize(count);
    out.vertexNormals.resize(count);
    out.points.resize(count);
    out.centroids.resize(count);
    out.normals.resize(count);
    std::vector<std::vector<int>> windings(count);
    std::vector<std::vector<uint32_t>> vertexFaces(vertices.size());
    for (size_t i = 0; i < count; ++i)
    {
        auto const& f = faces[i];
        out.normals[i] = Normal(planes.at(f.plane).normal);
        if (f.firstEdge < 0 || f.edgeCount < 3 || size_t(f.firstEdge) + f.edgeCount > surfEdges.size())
            continue;
        Vec centroid{};
        for (int j = 0; j < f.edgeCount; ++j)
        {
            int64_t se = surfEdges[f.firstEdge + j];
            int v = edges.at(std::abs(se)).ends[se < 0];
            windings[i].push_back(v);
            out.points[i].push_back(vertices.at(v));
            centroid = centroid + vertices.at(v);
            auto& list = vertexFaces.at(v);
            if (std::find(list.begin(), list.end(), uint32_t(i)) == list.end())
                list.push_back(uint32_t(i));
        }
        out.centroids[i] = centroid * (1.f / f.edgeCount);
    }
    for (size_t i = 0; i < count; ++i)
    {
        auto const& f = faces[i];
        bool const disp = f.displacement >= 0;
        auto& normals = out.vertexNormals[i];
        normals.assign(windings[i].size(), Vec{});
        for (size_t j = 0; j < windings[i].size(); ++j)
        {
            for (uint32_t k : vertexFaces[windings[i][j]])
            {
                if (k == i) continue;
                auto const& g = faces[k];
                if (!disp && g.displacement >= 0) continue;
                Vec n = out.normals[k];
                if (!disp)
                {
                    if (f.smoothing == 0 && g.smoothing == 0)
                    {
                        if (Dot(n, out.normals[i]) < kSmoothingThreshold) continue;
                    }
                    else
                    {
                        uint32_t group = f.smoothing & g.smoothing;
                        if ((group & kHardEdge) || !group) continue;
                    }
                }
                normals[j] = normals[j] + n;
                auto& list = out.neighbors[i];
                if (std::find(list.begin(), list.end(), k) == list.end())
                    list.push_back(k);
            }
        }
        // Opposite neighbours of a displacement can cancel out: keep the face normal then.
        for (auto& n : normals)
        {
            Vec sum = n + out.normals[i];
            n = Dot(sum, sum) > 1e-12f ? Normal(sum) : out.normals[i];
        }
    }
    return out;
}

// VRAD's GetPhongNormal: in the fan from the centroid to the edge containing the point, blend
// the face normal at the centroid with the normals of the edge's vertices.
Vec PhongNormal(Smoothing const& smoothing, size_t face, Vec spot)
{
    auto const& points = smoothing.points[face];
    auto const& normals = smoothing.vertexNormals[face];
    Vec const center = smoothing.centroids[face], facenormal = smoothing.normals[face];
    for (size_t j = 0; j < points.size(); ++j)
    {
        size_t k = (j + 1) % points.size();
        Vec v1 = points[j] - center, v2 = points[k] - center, vspot = spot - center;
        float aa = Dot(v1, v1), bb = Dot(v2, v2), ab = Dot(v1, v2);
        float det = aa * bb - ab * ab;
        if (std::abs(det) < 1e-12f || bb < 1e-12f) continue;
        float a1 = (bb * Dot(v1, vspot) - ab * Dot(vspot, v2)) / det;
        float a2 = (Dot(vspot, v2) - a1 * ab) / bb;
        if (a1 >= 0 && a2 >= 0)
        {
            Vec n = facenormal * (1 - a1 - a2) + normals[j] * a1 + normals[k] * a2;
            return Dot(n, n) > 1e-20f ? Normal(n) : facenormal;
        }
    }
    return facenormal;
}

// Interpolate over the same triangles that participate in ray queries. Outside
// the face, extend the closest edge rather than sampling across a wall.
Vertex AtLuxel(Mesh const& mesh, Vec uv)
{
    float closest = INFINITY;
    Vertex sample{};
    for (auto tri : mesh.triangles)
    {
        auto& a = mesh.vertices[tri[0]];
        auto& b = mesh.vertices[tri[1]];
        auto& c = mesh.vertices[tri[2]];
        Vec u = b.uv - a.uv, v = c.uv - a.uv, delta = uv - a.uv;
        float det = Cross(u, v).z;
        if (std::abs(det) >= 1e-10f)
        {
            float s = Cross(delta, v).z / det, t = Cross(u, delta).z / det;
            if (s >= -1e-5f && t >= -1e-5f && s + t <= 1.00001f)
                return {a.p * (1 - s - t) + b.p * s + c.p * t, uv, Normal(a.n * (1 - s - t) + b.n * s + c.n * t)};
        }
        // Sliver faces can collapse to a line in lightmap space. Their edges
        // still define a valid nearest sample even without a triangle inverse.
        for (int j = 0; j < 3; ++j)
        {
            auto& p = mesh.vertices[tri[j]];
            auto& q = mesh.vertices[tri[(j + 1) % 3]];
            Vec edge = q.uv - p.uv;
            float len2 = Dot(edge, edge);
            float k = len2 > 0 ? std::clamp(Dot(uv - p.uv, edge) / len2, 0.f, 1.f) : .5f;
            Vec offset = uv - p.uv - edge * k;
            if (Dot(offset, offset) < closest)
            {
                closest = Dot(offset, offset);
                sample = {p.p * (1 - k) + q.p * k, uv, Normal(p.n * (1 - k) + q.n * k)};
            }
        }
    }
    Check(std::isfinite(closest), "Degenerate lightmap UVs");
    return sample;
}

// Sample at the centre of the portion of a luxel that lies on this face.
// In particular, avoid casting rays exactly along a perpendicular wall.
Vec LuxelCenter(Mesh const& mesh, Vec uv)
{
    std::vector<Vec> poly, clipped;
    for (auto const& v : mesh.vertices)
        poly.push_back(v.uv - uv);
    for (Vec n : {Vec{1,0,0}, Vec{-1,0,0}, Vec{0,1,0}, Vec{0,-1,0}})
    {
        clipped.clear();
        Vec a = poly.back();
        float da = Dot(a,n) - .5f;
        for (auto b : poly)
        {
            float db = Dot(b,n) - .5f;
            if ((da > 0) != (db > 0))
                clipped.push_back(a + (b-a) * (da / (da-db)));
            if (db <= 0) clipped.push_back(b);
            a = b;
            da = db;
        }
        poly.swap(clipped);
        if (poly.empty()) return {uv.x,uv.y,-1};
    }
    Vec center{};
    for (Vec p : poly) center = center + p;
    return uv + center * (1.f / poly.size());
}

void AddChart(Layout& layout, Scene& scene, Mesh const& mesh, Face& f, size_t index, Texture const& tex, Vec flat,
    bool external, Smoothing const& smoothing, Vec offset)
{
    Check(f.size[0] >= 0 && f.size[1] >= 0 && f.size[0] < 4096 && f.size[1] < 4096, "Invalid lightmap size");
    unsigned directions = (tex.flags & SURF_BUMPLIGHT) ? 4 : 1;
    size_t count = (f.size[0] + 1) * (f.size[1] + 1);
    layout.charts.push_back({index, scene.samples.size(), count, directions});
    if (external)
    {
        Check(f.styles[0] == 0, "Expected static light style in slot 0");
        int styles = 1;
        while (styles < 4 && f.styles[styles] != 255) ++styles;
        Check(f.lightOffset >= 4 * styles && f.lightOffset % 4 == 0 &&
            size_t(f.lightOffset / 4) + count * directions * styles <= layout.colors, "Invalid source lightmap range");
    }
    else
    {
        f.styles[0] = 0;
        f.lightOffset = int(++layout.colors * 4);  // style 0 average precedes the luxels
        layout.colors += count * directions;
        Check(layout.colors <= 0x1000000 / 4, "Exceeded Source LDR lightmap limit");
    }
    size_t first = scene.samples.size();
    scene.samples.resize(first + count * directions);
    for (int y = 0; y <= f.size[1]; ++y)
        for (int x = 0; x <= f.size[0]; ++x)
        {
            Vec uv{float(x), float(y), 0};
            Vec center = f.displacement >= 0 ? uv : LuxelCenter(mesh, uv);
            Vertex hit = AtLuxel(mesh, center.z < 0 ? uv : center);
            // Light with VRAD's smoothed normal. Displacements already interpolate theirs.
            if (f.displacement < 0)
                hit.n = PhongNormal(smoothing, index, hit.p);
            size_t id = first + y * (f.size[0] + 1) + x;
            auto& base = scene.samples[id];
            base = {hit.p + offset, uint32_t(id), hit.n, uint32_t((tex.flags & SURF_NOSHADOWS) != 0), hit.n, 0};
            if (center.z < 0) base.flags |= 8; // No coverage. Gather adjacent valid samples only.
            if (directions == 1)
                continue;
            // Match Source TangentSpaceComputeBasis and RenderNext's BSP vertices.
            float sign = Dot(flat, Cross(tex.uv[0].dir, tex.uv[1].dir)) > 0 ? 1.f : -1.f;
            Vec s = Cross(hit.n, tex.uv[1].dir);
            if (Dot(s,s) < 1e-16f)
                s = Cross(hit.n, std::abs(hit.n.z) < .9f ? Vec{0,0,1} : Vec{0,1,0});
            s = Normal(s) * (-sign);
            Vec t = Cross(hit.n, s) * sign;
            Vec basis[] = {{0.81649658f, 0, 0.57735027f}, {-0.40824829f, 0.70710678f, 0.57735027f},
                {-0.40824829f, -0.70710678f, 0.57735027f}};
            for (int j = 0; j < 3; ++j)
            {
                Sample& sample = scene.samples[id + (j + 1) * count];
                sample = base;
                sample.basis = s * basis[j].x + t * basis[j].y + hit.n * basis[j].z;
            }
        }
    // The luxel's size on the surface: the larger spacing to the neighbouring luxels.
    int const w = f.size[0] + 1, h = f.size[1] + 1;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            size_t id = first + y * w + x;
            auto spacing = [&](size_t other) {
                Vec d = scene.samples[other].position - scene.samples[id].position;
                return std::sqrt(Dot(d, d));
            };
            float size = 0;
            if (w > 1) size = std::max(size, spacing(x + 1 < w ? id + 1 : id - 1));
            if (h > 1) size = std::max(size, spacing(y + 1 < h ? id + w : id - w));
            for (unsigned j = 0; j < directions; ++j)
                scene.samples[id + j * count].luxel = size;
        }
}
}  // namespace

Layout BuildScene(Bsp& bsp, Scene& scene, bool external)
{
    auto vertices = bsp.Read<Vec>(Vertices);
    auto edges = bsp.Read<Edge>(Edges);
    auto indices = bsp.Read<int>(SurfEdges);
    auto planes = bsp.Read<Plane>(Planes);
    auto textures = bsp.Read<Texture>(TexInfo);
    auto disps = bsp.Read<Disp>(DispInfo);
    auto offsets = bsp.Read<DispVertex>(DispVerts);
    auto models = bsp.Read<Model>(Models);
    Check(!models.empty() && models[0].first == 0 && size_t(models[0].count) <= bsp.faces.size(),
        "Invalid world model");
    if (models.size() > 1)
        std::cerr << "Warning: brush submodels receive light at their entity origin but do not cast shadows.\n";
    if (external)
    {
        // WORLDLIGHTS preserves VRAD's .rad emitters, attenuation and HDR intensity.
        for (auto const& w : bsp.Read<WorldLight>(bsp.hdr ? HdrWorldLights : WorldLights))
        {
            // Switched lights already have separate layers in the original lump.
            if (w.style != 0) continue;
            Check(w.type >= Emitter && w.type <= Sky && w.type != 4, "Unsupported world light");
            scene.lights.push_back({w.origin, LightType(w.type), w.intensity * 255.f, w.radius,
                w.direction, w.inner, w.attenuation, w.outer, w.exponent});
        }
        Check(scene.lights.size() <= 8192, "Too many world lights");
    }
    auto entities = bsp.Read<char>(Entities);
    std::string text(entities.begin(), entities.end());
    FindSkyCamera(text, scene);
    std::vector<Vec> faceOffsets(bsp.faces.size());
    {
        auto origins = SubmodelOrigins(text, models.size());
        for (size_t m = 1; m < models.size(); ++m)
            if (models[m].first >= 0 && models[m].count > 0)
                for (size_t i = size_t(models[m].first); i < size_t(models[m].first) + models[m].count && i < faceOffsets.size(); ++i)
                    faceOffsets[i] = origins[m];
    }
    if (scene.lights.empty())
    {
        Check(!bsp.hdr, "HDR lighting requires HDR world lights");
        scene.lights = ParseLights(text);
    }
    RestoreFades(text, scene.lights);
    bool brushes = BuildBrushes(bsp, scene, models[0], planes, textures);
    Layout layout;
    auto smoothing = PairEdges(bsp.faces, vertices, edges, indices, planes);
    layout.neighbors = smoothing.neighbors;
    if (external)
    {
        auto const& lump = bsp.header.lumps[bsp.hdr ? HdrLightData : LightData];
        // Existing PC maps (e.g. d1_canals_10) can exceed VBSP's 16 MiB writer limit.
        Check(!lump.compressed && lump.length % 4 == 0 && lump.length <= 64 * 1024 * 1024,
            "Invalid source lighting layout");
        layout.colors = lump.length / 4;
    }
    for (size_t i = 0; i < bsp.faces.size(); ++i)
    {
        auto& f = bsp.faces[i];
        auto const& tex = textures.at(f.texture);
        // VBSP stores an oriented plane index. side repeats the low bit.
        Vec flat = Normal(planes.at(f.plane).normal);
        if (!external)
        {
            std::fill_n(f.styles, 4, 255);
            f.lightOffset = -1;
        }
        auto [role,material] = scene.materials.bindings.at(f.texture);
        if (role == SurfaceRole::Ignore) continue;
        bool sky = role == SurfaceRole::Sky;
        Check(f.firstEdge >= 0 && f.edgeCount >= 3 && size_t(f.firstEdge) + f.edgeCount <= indices.size(),
            "Invalid face edges");
        Mesh mesh;
        for (int j = 0; j < f.edgeCount; ++j)
        {
            int64_t se = indices[f.firstEdge + j];
            Vec p = vertices.at(edges.at(std::abs(se)).ends[se < 0]);
            auto coord = [&](int axis) { return Dot(p, tex.lm[axis].dir) + tex.lm[axis].offset - f.mins[axis]; };
            mesh.vertices.push_back({p, {coord(0), coord(1), 0}, flat, BaseUV(p,&tex,scene.materials,material)});
            if (j >= 2)
                mesh.triangles.push_back({0, j - 1, j});
        }
        if (f.displacement >= 0)
            mesh = Displace(mesh, disps.at(f.displacement), offsets, f, flat);
        bool cutout = scene.materials.entries.at(material).cutoff >= 0;
        if (i < size_t(models[0].count) && (!brushes || sky || f.displacement >= 0 || cutout))
        {
            for (auto tri : mesh.triangles)
            {
                auto& a = mesh.vertices[tri[0]];
                auto& b = mesh.vertices[tri[1]];
                auto& c = mesh.vertices[tri[2]];
                AddTriangle(scene,a.p,b.p,c.p,flat,sky,material,a.base,b.base,c.base);
            }
        }
        if (role == SurfaceRole::Diffuse && (external ? f.lightOffset >= 0 : !(tex.flags & SURF_NOLIGHT)))
            AddChart(layout, scene, mesh, f, i, tex, flat, external, smoothing, faceOffsets[i]);
    }
    Check(!scene.surfaces.empty() && !scene.samples.empty(), "No bakeable world geometry");
    // On compiled maps the leaf flags encode sky visibility in the PVS.
    // Do not assume that VBSP-only maps have had these flags populated.
    auto nodes = bsp.Read<Node>(Nodes);
    auto leaves = bsp.Read<uint8_t>(Leaves);
    if (!nodes.empty() && (external || scene.skyScale > 0))
    {
        size_t stride = bsp.header.lumps[Leaves].version == 0 ? 56 : 32;
        auto areaFlags = [&](Vec p) {
            int n = models[0].head;
            for (size_t depth = 0; n >= 0; ++depth)
            {
                Check(depth < nodes.size(), "Invalid BSP tree");
                auto const& node = nodes.at(n);
                auto const& plane = planes.at(node.plane);
                n = node.children[Dot(p, plane.normal) < plane.distance];
            }
            size_t pos = size_t(~n) * stride + 6;
            return leaves.at(pos) | (leaves.at(pos+1) << 8);
        };
        int skyArea = scene.skyScale > 0 ? (areaFlags(scene.skyOrigin) & 511) : -1;
        bool haveSkyFlags = false;
        for (size_t i = 7; i < leaves.size(); i += stride)
            haveSkyFlags |= (leaves[i] & 10) != 0;
        for (auto& s : scene.samples)
        {
            int leaf = areaFlags(s.position + s.normal);
            if (external && haveSkyFlags && (leaf & 511) && !(leaf & (5 << 9))) s.flags |= 2;
            if ((leaf & 511) == skyArea) s.flags |= 4;
        }
    }
    return layout;
}
}  // namespace bake
