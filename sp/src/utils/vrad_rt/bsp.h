#pragma once
#include "bake.h"

#include <array>
#include <memory>

namespace bake
{
// PC VBSP disk layout, independent of the SDK ABI. All offsets are bytes.
enum LumpId
{
    Entities = 0,
    Planes = 1,
    TexData = 2,
    Vertices = 3,
    Nodes = 5,
    TexInfo = 6,
    Faces = 7,
    LightData = 8,
    Leaves = 10,
    Edges = 12,
    SurfEdges = 13,
    Models = 14,
    WorldLights = 15,
    LeafBrushes = 17,
    Brushes = 18,
    BrushSides = 19,
    DispInfo = 26,
    VertNormals = 30,
    VertNormalIndices = 31,
    DispVerts = 33,
    PakFile = 40,
    StringData = 43,
    StringTable = 44,
    LeafAmbientIndexHdr = 51,
    LeafAmbientIndex = 52,
    HdrLightData = 53,
    HdrWorldLights = 54,
    LeafAmbientLightingHdr = 55,
    LeafAmbientLighting = 56,
    HdrFaces = 58
};
struct Lump
{
    int offset, length, version, compressed;
};
struct Header
{
    int magic, version;
    Lump lumps[64];
    int revision;
};
struct Plane
{
    Vec normal;
    float distance;
    int type;
};
struct Face
{
    uint16_t plane;
    uint8_t side, onNode;
    int firstEdge;
    int16_t edgeCount, texture, displacement, fog;
    uint8_t styles[4];
    int lightOffset;
    float area;
    int mins[2], size[2], original;
    uint16_t primitives, firstPrimitive;
    uint32_t smoothing;
};
struct Axis
{
    Vec dir;
    float offset;
};
struct Texture
{
    Axis uv[2], lm[2];
    int flags, data;
};
struct Material
{
    Vec reflectivity;
    int name, width, height, viewWidth, viewHeight;
};
struct Edge
{
    uint16_t ends[2];
};
struct Model
{
    Vec mins, maxs, origin;
    int head, first, count;
};
struct Disp
{
    Vec start;
    int vertex, tri, power;
    uint8_t unused[112];
    uint32_t allowed[10];
};
struct DispVertex
{
    Vec direction;
    float distance, alpha;
};
struct WorldLight
{
    Vec origin, intensity, direction;
    int cluster, type, style;
    float inner, outer, exponent, radius;
    Vec attenuation;
    int flags, texture, owner;
};
static_assert(sizeof(Header) == 1036 && sizeof(Face) == 56 && sizeof(Texture) == 72 && sizeof(Disp) == 176
    && sizeof(WorldLight) == 88 && sizeof(Material) == 32);
using Bytes = std::vector<uint8_t>;
struct Bsp
{
    Header header;
    Bytes bytes;
    std::vector<Face> faces;
    bool hdr = false;
    explicit Bsp(fs::path const& path);
    template <class T>
    std::vector<T> Read(LumpId id) const
    {
        auto const& l = header.lumps[id];
        Check(!l.compressed && l.length % sizeof(T) == 0, "Compressed or invalid BSP lump");
        std::vector<T> data(l.length / sizeof(T));
        if (l.length)
            std::memcpy(data.data(), bytes.data() + l.offset, l.length);
        return data;
    }
    void Replace(LumpId id, std::span<uint8_t const> data, int version);
    template <class T>
    void Set(LumpId id, std::vector<T> const& data, int version = 0)
    {
        Replace(id, {reinterpret_cast<uint8_t const*>(data.data()), data.size() * sizeof(T)}, version);
    }
};
struct Chart
{
    size_t face, first, count;
    unsigned directions;
};
struct Layout
{
    std::vector<Chart> charts;
    size_t colors = 0;
    // VRAD's smoothing neighbours of each face (PairEdges), for gathering luxels across edges.
    std::vector<std::vector<uint32_t>> neighbors;
};
Layout BuildScene(Bsp& bsp, Scene& scene, bool external);
MaterialLibrary LoadMaterials(Bsp const& bsp, Options const& options);
uint32_t DecodeTexture(std::span<uint8_t const> bytes, std::vector<uint32_t>& pixels);
// The leaf ambient lighting of the BSP's leaves (ambient.cpp): job goes to Trace, then Encode
// returns the rtlight::Mode::Ambient payload.
struct LeafAmbient
{
    LeafAmbient(Bsp const& bsp, Scene const& scene);
    ~LeafAmbient();
    LeafAmbient(LeafAmbient const&) = delete;
    LeafAmbient& operator=(LeafAmbient const&) = delete;
    AmbientJob job;
    std::vector<uint8_t> Encode() const;
private:
    struct Data;
    std::unique_ptr<Data> data;
};
// The samples of a leaf ambient payload (rtlight::Mode::Ambient), and those VRAD stored in the
// BSP for its current layout (LDR or HDR), at their positions in the world.
std::vector<AmbientProbe> DecodeLeafAmbient(Bsp const& bsp, std::span<uint8_t const> payload);
std::vector<AmbientProbe> BspLeafAmbient(Bsp const& bsp);
// ColorRGBExp32 whose mantissa times two to the exponent is v.
std::array<uint8_t, 4> EncodeColor(Vec v);
void Export(Bsp& bsp, Layout const& layout, std::vector<Light> const& lights, std::vector<Lighting> const& result,
    Options const& options, std::vector<uint32_t>& depths, std::vector<uint8_t> const* ambient = nullptr);
}  // namespace bake
