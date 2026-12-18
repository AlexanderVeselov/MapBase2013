#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <vector>

// Shared by the x64 baker and Win32 renderer. Color layers follow LUMP_LIGHTING.
namespace rtlight
{
enum class Mode : uint32_t { Full = 0, Indirect = 1, NoEnvironmentDirect = 2, NoSun = 3, BounceSky = 5, Depth = 6,
    Ambient = 7 };

// Depth payload in uint32 words. Record zero references the matching
// BounceSky layer. Records 1..N follow style-zero WORLDLIGHTS, including sky.
// Each record is {offset, edge, fadeStart, fadeEnd, cap} (last three asfloat).
// Six faces follow, two positive FP16 axial depths per word.
constexpr uint32_t depthStride = 5;
constexpr uint32_t maxDepthBytes = 100u * 1024 * 1024;

// Ambient payload: VRAD's leaf ambient lighting (ComputePerLeafAmbientLighting) for the
// style-zero lights of the baked BSP. A uint32 leaf count, then the LEAF_AMBIENT_INDEX lump
// ({uint16 count, uint16 first} per leaf; a leaf without samples names the leaf whose samples
// it borrows), then the LEAF_AMBIENT_LIGHTING lump (six RGBE sides, x, y, z, pad per sample).
constexpr uint32_t ambientSampleBytes = 28;
constexpr uint32_t maxAmbientBytes = 64u * 1024 * 1024;

// Mirrors VradRuntimeRadius and VradRuntimeWeight (vrad_light.hlsli): the
// distance within which RenderNext lights a style-zero local source per pixel.
// The shader is the reference; the client uses this to cull and split.
// Emissive surfaces (type 0) have none: they are baked completely.
constexpr float runtimeThreshold = 1.f / 256;
constexpr float runtimeMaxRadius = 4096;

inline float RuntimeRadius(uint32_t type, float peak, float c, float l, float q, float fadeStart, float fadeEnd,
    float cap)
{
    if (type == 0)
        return 0;
    float target = peak / runtimeThreshold;
    float radius = runtimeMaxRadius;
    bool capped = cap > 0 && c + cap * (l + cap * q) < target;
    if (!capped && q > 0)
        radius = (std::sqrt((std::max)(l*l - 4*q*(c - target), 0.f)) - l) / (2*q);
    else if (!capped && l > 0)
        radius = (target - c) / l;
    if (fadeEnd > fadeStart)
        radius = (std::min)(radius, fadeEnd);
    return (std::min)((std::max)(radius, 1.f), runtimeMaxRadius);
}

inline float RuntimeWeight(float distance, float radius)
{
    if (radius <= 0)
        return 0;
    float t = (std::min)((std::max)((distance - .5f * radius) / (.5f * radius), 0.f), 1.f);
    return 1 - t * t * (3 - 2 * t);
}

// The HDR bit is part of the on-disk tag. HDR and LDR may have identical sizes.
inline Mode FileMode(Mode mode, bool hdr)
{
    return static_cast<Mode>(static_cast<uint32_t>(mode) | (hdr ? 0x100u : 0u));
}

inline char const* Suffix(Mode mode, bool hdr = false)
{
    if (mode == Mode::BounceSky)
        return hdr ? ".bounce.hdr.lmp" : ".bounce.lmp";
    if (mode == Mode::Depth)
        return hdr ? ".depth.hdr.lmp" : ".depth.lmp";
    if (mode == Mode::Full)
        return hdr ? ".rt.hdr.lmp" : ".rt.lmp";
    if (mode == Mode::Indirect)
        return hdr ? ".indirect.hdr.lmp" : ".indirect.lmp";
    if (mode == Mode::NoSun)
        return hdr ? ".nosun.hdr.lmp" : ".nosun.lmp";
    if (mode == Mode::Ambient)
        return hdr ? ".ambient.hdr.lmp" : ".ambient.lmp";
    return hdr ? ".noenv.hdr.lmp" : ".noenv.lmp";
}

struct Header
{
    uint32_t magic = 0x4d4c5452; // RTLM, little endian
    // 2: BounceSky holds all of the emissive surfaces' light (RuntimeRadius).
    uint32_t version = 2;
    Mode mode = Mode::Full;
    uint32_t bytes = 0;
    uint64_t bspHash = 0;
    uint64_t lightingHash = 0;
};
static_assert(sizeof(Header) == 32, "Unexpected RTLM layout");

inline uint64_t Hash(void const* data, size_t size)
{
    auto bytes = static_cast<uint8_t const*>(data);
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

inline bool Load(void const* file, size_t size, Mode requested, uint64_t bspHash,
    void* lighting, size_t lightingBytes)
{
    const uint32_t mode = uint32_t(requested) & ~0x100u;
    if (!file || !lighting || !lightingBytes || size < sizeof(Header) ||
        size - sizeof(Header) != lightingBytes || mode == 4 || mode > uint32_t(Mode::Ambient))
        return false;
    Header h;
    std::memcpy(&h, file, sizeof(h));
    auto payload = static_cast<uint8_t const*>(file) + sizeof(h);
    if (h.magic != Header{}.magic || h.version != Header{}.version || h.mode != requested ||
        h.bspHash != bspHash || h.bytes != lightingBytes || h.lightingHash != Hash(payload, lightingBytes))
        return false;
    std::memcpy(lighting, payload, lightingBytes);
    return true;
}

inline bool LoadDepth(void const* file, size_t size, bool hdr, uint64_t bspHash,
    void const* bounce, size_t bytes, std::vector<uint32_t>& depths)
{
    if (!bounce || size < sizeof(Header) + depthStride * 4 || size > maxDepthBytes
        || (size - sizeof(Header)) % 4)
        return false;
    std::vector<uint32_t> data((size - sizeof(Header)) / 4);
    if (!Load(file, size, FileMode(Mode::Depth, hdr), bspHash, data.data(), size - sizeof(Header)))
        return false;
    uint32_t n = data[2], offset = depthStride * (n + 1);
    if ((uint64_t(data[1]) << 32 | data[0]) != Hash(bounce, bytes)
        || n > 8192 || offset > data.size())
        return false;
    for (uint32_t i = 1; i <= n; ++i)
    {
        auto record = data.data() + i * depthStride;
        uint32_t edge = record[1];
        if (!edge && !record[0]) continue;
        if (edge < 8 || edge > 1024 || (edge & (edge - 1)) || record[0] != offset
            || offset + 3 * edge * edge > data.size()) return false;
        offset += 3 * edge * edge;
    }
    if (offset != data.size()) return false;
    depths.swap(data);
    return true;
}

inline bool LoadAmbient(void const* file, size_t size, bool hdr, uint64_t bspHash, uint32_t leafCount,
    std::vector<uint8_t>& payload)
{
    if (size < sizeof(Header) + 4 || size > maxAmbientBytes)
        return false;
    std::vector<uint8_t> data(size - sizeof(Header));
    if (!Load(file, size, FileMode(Mode::Ambient, hdr), bspHash, data.data(), data.size()))
        return false;
    uint32_t leaves;
    std::memcpy(&leaves, data.data(), 4);
    size_t const table = 4 + size_t(leaves) * 4;
    if (leaves != leafCount || table > data.size() || (data.size() - table) % ambientSampleBytes)
        return false;
    size_t const samples = (data.size() - table) / ambientSampleBytes;
    for (uint32_t i = 0; i < leaves; ++i)
    {
        uint16_t entry[2];
        std::memcpy(entry, data.data() + 4 + i * 4, 4);
        if (entry[0] ? size_t(entry[1]) + entry[0] > samples : entry[1] >= leaves)
            return false;
    }
    payload.swap(data);
    return true;
}
}
