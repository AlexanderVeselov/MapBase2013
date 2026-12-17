#pragma once

#include "mathlib/mathlib.h"

#include <cstdint>
#include <string>

// One quad of a detail sprite, as Source's detail object system emits it: the corners are
// origin + sway, origin + height, origin + height + width and origin + width + sway, with the
// texture coordinates uv_ul at the first corner and uv_lr at the third. The color is RGBA8 in
// gamma space: vertex color, which the shader converts to linear, and the fade alpha.
struct DetailQuad
{
    Vector origin;
    uint32_t color = 0;
    Vector width;
    float padding0 = 0.0f;
    Vector height;
    float padding1 = 0.0f;
    Vector sway;
    float padding2 = 0.0f;
    float uv_ul[2] = {};
    float uv_lr[2] = {};
};
static_assert(sizeof(DetailQuad) == 80, "DetailQuad must match render_detail.vs");

struct Vertex
{
    Vector pos;
    Vector normal;
    float uv[2];
    float lightmap_uv[2];
    float bone_weights[4] = {};
    uint32_t bone_indices[4] = {};
    float blend_weight = 0.0f;
    // Studio models: studiomdl's tangent S and binormal sign (w). w = 0 builds the frame from
    // texture-space derivatives in the pixel shader.
    float tangent[4] = {};
};

struct SceneTransform
{
    float m[4][4] = {};
};

inline SceneTransform MakeIdentitySceneTransform()
{
    SceneTransform transform = {};
    transform.m[0][0] = 1.0f;
    transform.m[1][1] = 1.0f;
    transform.m[2][2] = 1.0f;
    transform.m[3][3] = 1.0f;
    return transform;
}

inline SceneTransform MakeSceneTransform(matrix3x4_t const& source_transform)
{
    SceneTransform transform = {};

    transform.m[0][0] = source_transform[0][0];
    transform.m[0][1] = source_transform[1][0];
    transform.m[0][2] = source_transform[2][0];
    transform.m[0][3] = 0.0f;

    transform.m[1][0] = source_transform[0][1];
    transform.m[1][1] = source_transform[1][1];
    transform.m[1][2] = source_transform[2][1];
    transform.m[1][3] = 0.0f;

    transform.m[2][0] = source_transform[0][2];
    transform.m[2][1] = source_transform[1][2];
    transform.m[2][2] = source_transform[2][2];
    transform.m[2][3] = 0.0f;

    transform.m[3][0] = source_transform[0][3];
    transform.m[3][1] = source_transform[1][3];
    transform.m[3][2] = source_transform[2][3];
    transform.m[3][3] = 1.0f;

    return transform;
}

struct RenderInstance
{
    static constexpr uint32_t kShadowOnly = 2;
    static constexpr uint32_t kColorOnly = 3;
    // Overlays and decals: drawn over the opaque scene before translucents, never cast shadows.
    static constexpr uint32_t kDecal = 4;
    // View models: drawn in the main view only, with the view model projection in front of the
    // scene. They cast no shadows and are not traced.
    static constexpr uint32_t kViewModel = 5;
    // Water surfaces (the Water shader): drawn in the main view after the opaque scene with the
    // water reflection and refraction views. They cast no shadows and are not traced.
    static constexpr uint32_t kWater = 6;
    static constexpr uint32_t kInvalidAmbientCubeOffset = UINT32_MAX;
    static constexpr uint32_t kInvalidBoneOffset = UINT32_MAX;
    static constexpr uint32_t kNoEyeball = UINT32_MAX;
    static constexpr uint32_t kVisible = 1;
    static constexpr uint32_t kHidden = 0;

    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t vertex_offset = 0;
    uint32_t index_offset = 0;
    uint32_t index_count = 0;
    uint32_t material_index = 0;
    uint32_t transform_index = 0;
    uint32_t local_cubemap = 0;
    uint32_t ambient_cube_offset = kInvalidAmbientCubeOffset;
    uint32_t bone_offset = kInvalidBoneOffset;
    uint32_t bone_count = 0;
    uint32_t is_visible = kVisible;
    uint32_t static_color_offset = UINT32_MAX;
    uint32_t lightmap_index = 0;
    uint32_t use_coverage = 0;
    // Eye meshes: the bone palette slot that holds the eyeball's Eyes shader constants
    // ($eyeorigin, $eyeup, $irisu, $irisv as rows), set per frame like studiorender does.
    uint32_t eyeball = kNoEyeball;
};

static_assert(sizeof(RenderInstance) == 72, "RenderInstance must match HLSL InstanceData layout");

struct AmbientCubeColorData
{
    float color[4] = {};
};

struct SceneBoneMatrix
{
    float m[4][4] = {};
};

struct SceneLight
{
    static constexpr uint32_t kInvalidShadowmapIndex = UINT32_MAX;

    float direction[3] = {0.0f, 0.0f, -1.0f};
    uint32_t shadowmap_index = kInvalidShadowmapIndex;
    float radiance[3] = {};
};

static_assert(sizeof(SceneLight) == 28, "SceneLight must match HLSL Light layout");

struct RuntimeLight
{
    float position[3];
    float radius;
    float color[3];
    uint32_t flags;
    float direction[3];
    float outer_cos;
    float inner_cos;
    float min_light;
};
static_assert(sizeof(RuntimeLight) == 56, "RuntimeLight must match HLSL");

inline SceneBoneMatrix MakeSceneBoneMatrix(matrix3x4_t const& source_transform)
{
    SceneBoneMatrix bone_matrix = {};

    bone_matrix.m[0][0] = source_transform[0][0];
    bone_matrix.m[0][1] = source_transform[1][0];
    bone_matrix.m[0][2] = source_transform[2][0];
    bone_matrix.m[0][3] = 0.0f;

    bone_matrix.m[1][0] = source_transform[0][1];
    bone_matrix.m[1][1] = source_transform[1][1];
    bone_matrix.m[1][2] = source_transform[2][1];
    bone_matrix.m[1][3] = 0.0f;

    bone_matrix.m[2][0] = source_transform[0][2];
    bone_matrix.m[2][1] = source_transform[1][2];
    bone_matrix.m[2][2] = source_transform[2][2];
    bone_matrix.m[2][3] = 0.0f;

    bone_matrix.m[3][0] = source_transform[0][3];
    bone_matrix.m[3][1] = source_transform[1][3];
    bone_matrix.m[3][2] = source_transform[2][3];
    bone_matrix.m[3][3] = 1.0f;

    return bone_matrix;
}

struct ReflectionProbe
{
    Vector origin;
    std::string texture_name;
    uint32_t texture_id = UINT32_MAX;
};
