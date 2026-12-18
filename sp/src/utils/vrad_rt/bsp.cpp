#include "bsp.h"
#include <fstream>
#include <iostream>
#include <map>

namespace bake
{
Bsp::Bsp(fs::path const& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    auto n = in.tellg();
    Check(n >= std::streamoff(sizeof(Header)) && n <= INT32_MAX, "Missing, truncated or oversized BSP");
    bytes.resize(size_t(n));
    in.seekg(0);
    Check(bool(in.read(reinterpret_cast<char*>(bytes.data()), n)), "Could not read BSP");
    std::memcpy(&header, bytes.data(), sizeof(header));
    Check(header.magic == 0x50534256 && (header.version == 19 || header.version == 20), "Expected PC VBSP v19 or v20");
    std::vector<std::pair<int, int>> ranges;
    for (auto const& l : header.lumps)
    {
        if (!l.length)
            continue;
        Check(l.offset >= int(sizeof(Header)) && l.length > 0 && int64_t(l.offset) + l.length <= n,
            "Invalid BSP lump range");
        ranges.emplace_back(l.offset, l.offset + l.length);
    }
    std::sort(ranges.begin(), ranges.end());
    for (size_t i = 1; i < ranges.size(); ++i)
        Check(ranges[i - 1].second <= ranges[i].first, "Overlapping BSP lumps");
    Check(header.lumps[Faces].version == 1 || header.lumps[Faces].version == 0, "Unsupported face version");
    faces = Read<Face>(Faces);
    Check(!faces.empty() && faces.size() <= 65536, "Invalid face count");
}

void Bsp::Replace(LumpId id, std::span<uint8_t const> data, int version)
{
    auto& l = header.lumps[id];
    // Preserve all unrelated file offsets (including absolute game-lump pointers).
    if (data.size() > size_t(l.length))
    {
        bytes.resize((bytes.size() + 3) & ~size_t(3));
        Check(bytes.size() + data.size() <= INT32_MAX, "BSP exceeds signed offset limit");
        l.offset = int(bytes.size());
        bytes.resize(bytes.size() + data.size());
    }
    l.length = int(data.size());
    l.version = version;
    l.compressed = 0;
    if (!data.empty())
        std::memcpy(bytes.data() + l.offset, data.data(), data.size());
}

namespace
{
struct Color
{
    uint8_t r, g, b;
    int8_t exponent;
};
static_assert(sizeof(Color) == 4);
Color Encode(Vec v)
{
    Check(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z), "Non-finite light value");
    float peak = std::max({v.x, v.y, v.z});
    if (peak < 1e-30f)
        return {};
    int exp = 0;
    std::frexp(peak, &exp);
    exp -= 8;
    auto channel = [&](float f) { return uint8_t(std::clamp(std::ldexp(f, -exp), 0.f, 255.f)); };
    return {channel(v.x), channel(v.y), channel(v.z), int8_t(exp)};
}

std::vector<Color> Pack(Layout const& layout, Bsp const& bsp, std::vector<Lighting> const& result, Mode mode)
{
    std::vector<Color> pixels(layout.colors);
    for (auto const& chart : layout.charts)
    {
        auto const& face = bsp.faces[chart.face];
        size_t start = face.lightOffset / 4;
        // Keep switchable lights separate from the rebaked static layer. Source
        // stores the per-style averages backwards immediately before lightofs.
        if (face.styles[1] != 255 && mode != Mode::Indirect)
        {
            auto const& lump = bsp.header.lumps[bsp.hdr ? HdrLightData : LightData];
            auto source = bsp.bytes.data() + lump.offset;
            size_t stride = chart.count * chart.directions;
            for (size_t s = 1; s < 4 && face.styles[s] != 255; ++s)
            {
                size_t offset = start + s * stride;
                std::memcpy(&pixels[offset], source + offset * sizeof(Color), stride * sizeof(Color));
                size_t avg = start - 1 - s;
                std::memcpy(&pixels[avg], source + avg * sizeof(Color), sizeof(Color));
            }
        }
        Vec average{};
        for (size_t j = 0; j < chart.count * chart.directions; ++j)
        {
            Vec color = result.at(chart.first + j).Resolve(mode);
            pixels.at(start + j) = Encode(color);
            if (j < chart.count)
                average = average + color;
        }
        pixels.at(start - 1) = Encode(average * (1.f / chart.count));
    }
    return pixels;
}

void SetWorldLights(Bsp& bsp, std::vector<Light> const& lights)
{
    struct Node
    {
        int plane, children[2];
        uint8_t other[20];
    };
    auto nodes = bsp.Read<Node>(Nodes);
    auto planes = bsp.Read<Plane>(Planes);
    auto leaves = bsp.Read<uint8_t>(Leaves);
    auto cluster = [&](Vec p) -> int
    {
        if (nodes.empty() || leaves.empty())
            return -1;
        int n = 0;
        for (size_t depth = 0; n >= 0; ++depth)
        {
            Check(depth < nodes.size(), "Cyclic BSP tree");
            auto& node = nodes.at(n);
            auto& plane = planes.at(node.plane);
            n = node.children[Dot(plane.normal, p) < plane.distance];
        }
        size_t stride = bsp.header.lumps[Leaves].version == 0 ? 56 : 32;
        size_t offset = size_t(~n) * stride + 4;
        Check(offset + 2 <= leaves.size(), "Invalid BSP leaf");
        int16_t value;
        std::memcpy(&value, leaves.data() + offset, 2);
        return value;
    };
    std::vector<WorldLight> world;
    for (auto const& l : lights)
        world.push_back({l.origin, l.intensity * (1.f / 255), l.direction, cluster(l.origin), l.type, 0, l.inner,
            l.outer, l.exponent, l.radius, l.attenuation, 0, 0, 0});
    bsp.Set(WorldLights, world);
}

// VBSP alone can leave these empty. Preserve authored/VRAD normals on a rebake.
void EnsureVertexNormals(Bsp& bsp)
{
    if (bsp.header.lumps[VertNormals].length && bsp.header.lumps[VertNormalIndices].length)
        return;
    auto planes = bsp.Read<Plane>(Planes);
    std::map<uint16_t, uint16_t> ids;
    std::vector<Vec> normals;
    std::vector<uint16_t> indices;
    for (auto const& face : bsp.faces)
    {
        auto [it, inserted] = ids.emplace(face.plane, uint16_t(normals.size()));
        if (inserted)
            normals.push_back(planes.at(face.plane).normal);
        Check(indices.size() + face.edgeCount <= 256000, "Too many vertex normal indices");
        indices.insert(indices.end(), face.edgeCount, it->second);
    }
    bsp.Set(VertNormals, normals);
    bsp.Set(VertNormalIndices, indices);
}

void Write(fs::path const& path, std::span<uint8_t const> bytes)
{
    auto tmp = path;
    tmp += ".tmp";
    Check(!fs::exists(tmp), "Temporary output already exists");
    try
    {
        std::ofstream out(tmp, std::ios::binary);
        out.write(reinterpret_cast<char const*>(bytes.data()), bytes.size());
        out.close();
        Check(bool(out), "Cannot write output file");
        fs::rename(tmp, path);
    }
    catch (...)
    {
        std::error_code ec;
        fs::remove(tmp, ec);
        throw;
    }
    std::cout << "Wrote " << path << " (" << bytes.size() << " bytes)\n";
}
}  // namespace

static void UpdateMap(Bsp& bsp, Layout const& layout, std::vector<Light> const& lights,
    std::vector<Lighting> const& result, Options const& options)
{
    // Keep an existing trailing pak at the end if lighting needs extra space.
    Lump& pak = bsp.header.lumps[PakFile];
    Bytes tail;
    if (pak.length && size_t(pak.offset) + pak.length == bsp.bytes.size())
    {
        tail.assign(bsp.bytes.begin() + pak.offset, bsp.bytes.end());
        bsp.bytes.resize(pak.offset);
    }
    auto primary = Pack(layout, bsp, result, options.bspMode);
    bsp.Set(Faces, bsp.faces, 1);
    bsp.Set(LightData, primary, 1);
    SetWorldLights(bsp, lights);
    EnsureVertexNormals(bsp);
    if (!tail.empty())
    {
        bsp.bytes.resize((bsp.bytes.size() + 3) & ~size_t(3));
        Check(bsp.bytes.size() + tail.size() <= INT32_MAX, "BSP exceeds signed offset limit");
        pak.offset = int(bsp.bytes.size());
        bsp.bytes.insert(bsp.bytes.end(), tail.begin(), tail.end());
    }
    std::memcpy(bsp.bytes.data(), &bsp.header, sizeof(Header));
}

std::array<uint8_t, 4> EncodeColor(Vec v)
{
    Color c = Encode(v);
    return {c.r, c.g, c.b, uint8_t(c.exponent)};
}

void Export(Bsp& bsp, Layout const& layout, std::vector<Light> const& lights, std::vector<Lighting> const& result,
    Options const& options, std::vector<uint32_t>& depths, std::vector<uint8_t> const* ambient)
{
    if (!options.external)
        UpdateMap(bsp, layout, lights, result, options);
    uint64_t hash = rtlight::Hash(bsp.bytes.data(), bsp.bytes.size());
    auto writeLayer = [&](Mode mode, auto const& layer)
    {
        rtlight::Header header;
        header.mode = rtlight::FileMode(mode, bsp.hdr);
        header.bytes = uint32_t(layer.size() * sizeof(layer[0]));
        header.bspHash = hash;
        header.lightingHash = rtlight::Hash(layer.data(), header.bytes);
        Bytes file(sizeof(header) + header.bytes);
        std::memcpy(file.data(), &header, sizeof(header));
        std::memcpy(file.data() + sizeof(header), layer.data(), header.bytes);
        Write(fs::path(options.output).replace_extension(rtlight::Suffix(mode, bsp.hdr)), file);
        return header.lightingHash;
    };
    auto sidecar = [&](Mode mode) { return writeLayer(mode, Pack(layout, bsp, result, mode)); };
    if (options.indirectFile)
        sidecar(Mode::Indirect);
    if (options.noEnvFile)
        sidecar(Mode::NoEnvironmentDirect);
    if (options.external || options.noEnvFile)
    {
        sidecar(Mode::NoSun);
        sidecar(Mode::Full);
        if (options.external)
        {
            uint64_t bounce = sidecar(Mode::BounceSky);
            depths[0] = uint32_t(bounce);
            depths[1] = uint32_t(bounce >> 32);
            writeLayer(Mode::Depth, depths);
            if (ambient)
                writeLayer(Mode::Ambient, *ambient);
        }
    }
    if (!options.external)
        Write(options.output, bsp.bytes);
}
}  // namespace bake
