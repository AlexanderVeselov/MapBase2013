#pragma once

#include "rt_lightmaps.h"
#include <cstddef>
#include <cstdint>

// 'full' is only changed on success. 'no_sun' is scratch on failure. 'rays' is the number of
// indirect light paths per sample; each value has its own cached Full, NoSun, BounceSky, depth and
// ambient files.
// 'rebake' ignores that cache and replaces it with a new bake. 'ambient' receives the leaf ambient
// lighting of the BSP's 'leaf_count' leaves (rtlight::Mode::Ambient).
bool LoadOrBakeShadowLightmaps(char const* game_dir, uint64_t hash, bool hdr, void const* bsp, size_t bsp_size,
    size_t bytes, void* full, void* no_sun, bool allow_bake, unsigned rays,
    void* bounce, std::vector<uint32_t>& depths, uint32_t leaf_count, std::vector<uint8_t>& ambient,
    bool rebake = false);
