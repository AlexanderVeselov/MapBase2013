#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Shared by the x64 baker and the Win32 renderer. The payload has exactly the
// layout of LUMP_LIGHTING, including the per-face average colors before lightofs.
namespace rtlight
{
enum class Mode : uint32_t { Full = 0, Indirect = 1, NoEnvironmentDirect = 2, NoSun = 3 };

// The HDR bit is part of the on-disk tag. HDR and LDR may have identical sizes.
inline Mode FileMode(Mode mode, bool hdr)
{
    return static_cast<Mode>(static_cast<uint32_t>(mode) | (hdr ? 0x100u : 0u));
}

inline char const* Suffix(Mode mode, bool hdr = false)
{
    if (mode == Mode::Full)
        return hdr ? ".rt.hdr.lmp" : ".rt.lmp";
    if (mode == Mode::Indirect)
        return hdr ? ".indirect.hdr.lmp" : ".indirect.lmp";
    if (mode == Mode::NoSun)
        return hdr ? ".nosun.hdr.lmp" : ".nosun.lmp";
    return hdr ? ".noenv.hdr.lmp" : ".noenv.lmp";
}

struct Header
{
    uint32_t magic = 0x4d4c5452; // RTLM, little endian
    uint32_t version = 1;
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
    if (!file || !lighting || !lightingBytes || size < sizeof(Header) ||
        size - sizeof(Header) != lightingBytes || (uint32_t(requested) & ~0x100u) > uint32_t(Mode::NoSun))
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
}
