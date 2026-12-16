#pragma once

#include "mathlib/vector.h"

#include <cstdint>

struct ShadowMatrix
{
    float m[4][4] = {};
    float split = 0, fade_start = 0, texel_size = 0, inv_resolution = 0;
    uint32_t atlas_tile = 0;  // local shadow tile corner x | y << 8 in 128-texel cells, kNoTile without casters
    float padding[3] = {};
};
static_assert(sizeof(ShadowMatrix) == 96, "CSM buffer layout");

inline ShadowMatrix MakeIdentityShadowMatrix()
{
    ShadowMatrix matrix = {};
    matrix.m[0][0] = 1.0f;
    matrix.m[1][1] = 1.0f;
    matrix.m[2][2] = 1.0f;
    matrix.m[3][3] = 1.0f;
    return matrix;
}

struct LocalShadowBinding
{
    Vector origin;
    uint32_t faces;
    Vector intensity;
    uint32_t type;
    Vector direction;
    float inner;
    Vector attenuation;
    float outer;
    float exponent;
    uint32_t in_ambient;
};
static_assert(sizeof(LocalShadowBinding) == 72);
