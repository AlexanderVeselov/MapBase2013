#include "tasks/shadows/local_shadow_cache.h"

int main()
{
    using namespace local_shadows;
    int16_t const box[4] = {0, 7, 32, 29};
    StaticProjection const projection{15458, StaticProjection::Pack(box)};
    if (projection.packed_rect != 0x1d200700u) return 1;
    int16_t r[4];
    projection.Unpack(r);
    if (!std::equal(r, r + 4, box)) return 2;

    int16_t fit[4] = {32, 32, 0, 0};
    int16_t const visible[4] = {3, 5, 23, 16};
    int16_t const empty[4] = {};
    int16_t const touching[4] = {23, 6, 32, 10};
    if (IncludeProjection(r, empty, fit) || IncludeProjection(touching, visible, fit)) return 3;
    if (fit[0] != 32 || fit[1] != 32 || fit[2] || fit[3]) return 4;

    int16_t const clipped[4] = {3, 7, 23, 16};
    if (!IncludeProjection(r, visible, fit) || !std::equal(fit, fit + 4, clipped)) return 5;
    int16_t const second[4] = {12, 0, 20, 10};
    if (!IncludeProjection(second, visible, fit) || !std::equal(fit, fit + 4, visible)) return 6;
    // A contained projection can still raise the requested texel density.
    if (!IncludeProjection(r, visible, fit) || !std::equal(fit, fit + 4, visible)) return 7;

    StaticDepthCache cache;
    DepthTile a{0, 0, 128, {}}, b{128, 0, 128, {}}, c{0, 128, 128, {}};
    cache.tiles = {a, b, c};
    if (!cache.Contains(a) || !cache.Contains(b) || !cache.Contains(c)) return 8;
    DepthTile changed = b;
    changed.matrix[15] = 1;
    if (cache.Contains(changed) || !cache.Contains(a)) return 9;
    DepthTile bigger{0, 0, 256, {}};
    if (cache.Contains(bigger) || cache.Contains({256, 0, 128, {}})) return 10;
    // Reusing the region for a larger tile evicts all overlapping footprints.
    cache.tiles = {bigger};
    if (cache.Contains(a) || cache.Contains(b) || cache.Contains(c)) return 11;
    cache = {};
    if (cache.Contains(bigger)) return 12;
    return 0;
}
