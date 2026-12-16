#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace local_shadows
{
// Two flat uint2 buffers. Face 6 * BSP light ID + side owns [first, first + count).
// Instance indices address the same static prefix as the scene's instance buffer.
struct FaceRange
{
    uint32_t first, count;
};

struct StaticProjection
{
    uint32_t instance, packed_rect; // x0, y0, x1, y1 in ascending byte order

    static uint32_t Pack(int16_t const (&r)[4])
    {
        return uint32_t(r[0]) | uint32_t(r[1]) << 8 | uint32_t(r[2]) << 16 | uint32_t(r[3]) << 24;
    }

    void Unpack(int16_t (&r)[4]) const
    {
        for (int i = 0; i < 4; ++i)
            r[i] = int16_t((packed_rect >> (8 * i)) & 255);
    }
};
static_assert(sizeof(FaceRange) == 8 && sizeof(StaticProjection) == 8);

struct StaticProjectionCache
{
    uint32_t instance_count = UINT32_MAX;
    std::vector<FaceRange> faces;
    std::vector<StaticProjection> projections;
};

// Only the physical footprint and the world-to-shadow transform affect stored
// depth. A light's matrix slot and fade can change without changing any texels.
struct DepthTile
{
    int x, y, size;
    std::array<uint32_t, 16> matrix;
};

struct StaticDepthCache
{
    bool initialized = false;
    std::vector<std::array<uint32_t, 4>> casters; // shadow flags and three cutout textures per prop mesh
    std::vector<DepthTile> tiles; // previous frame only, in atlas scan order

    bool Contains(DepthTile const& tile) const
    {
        auto it = std::lower_bound(tiles.begin(), tiles.end(), tile, [](DepthTile const& a, DepthTile const& b) {
            return a.y != b.y ? a.y < b.y : a.x < b.x;
        });
        return it != tiles.end() && it->x == tile.x && it->y == tile.y
            && it->size == tile.size && it->matrix == tile.matrix;
    }
};

// Only the clipped part contributes to the fit and to the desired texel density.
inline bool IncludeProjection(int16_t const (&r)[4], int16_t const (&visible)[4], int16_t (&fit)[4])
{
    int16_t x0 = (std::max)(r[0], visible[0]), y0 = (std::max)(r[1], visible[1]);
    int16_t x1 = (std::min)(r[2], visible[2]), y1 = (std::min)(r[3], visible[3]);
    if (x0 >= x1 || y0 >= y1)
        return false;
    fit[0] = (std::min)(fit[0], x0);
    fit[1] = (std::min)(fit[1], y0);
    fit[2] = (std::max)(fit[2], x1);
    fit[3] = (std::max)(fit[3], y1);
    return true;
}
}
