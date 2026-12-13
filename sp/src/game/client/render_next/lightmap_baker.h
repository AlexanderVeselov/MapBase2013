#pragma once

#include <cstddef>
#include <cstdint>

// 'full' is only changed on success. 'no_sun' is scratch on failure.
bool LoadOrBakeSunLightmaps(char const* game_dir, uint64_t hash, bool hdr, void const* bsp, size_t bsp_size,
    size_t bytes, void* full, void* no_sun, bool allow_bake);
