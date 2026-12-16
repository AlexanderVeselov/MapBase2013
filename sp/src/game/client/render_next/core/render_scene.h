#pragma once

#include "../source_adapter/bsp/bsp_loader.h"
#include "../tasks/shadows/local_shadow_cache.h"
#include "../tasks/shadows/sun_cascades.h"
#include "../backend/mirrored_buffer.h"
#include "motion_history.h"
#include "../source_adapter/materials/source_material_manager.h"

#include "gpu_command_buffer.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <array>
#include <string>
#include <unordered_map>
#include <map>
#include <tuple>
#include <vector>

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
    static constexpr uint32_t kInvalidAmbientCubeOffset = UINT32_MAX;
    static constexpr uint32_t kInvalidBoneOffset = UINT32_MAX;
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
};

static_assert(sizeof(RenderInstance) == 68, "RenderInstance must match HLSL InstanceData layout");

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

struct RenderScene
{
    static constexpr uint32_t kMaxShadowmaps = sun_csm::count;
    static constexpr uint32_t kShadowmapResolution = sun_csm::resolution;

    // Also read by the ray traced sun shadows for the texture coordinates of alpha-tested hits.
    // Chunked: the static geometry of a large map is hundreds of MB on the CPU.
    MirroredBuffer<Vertex> vertices{gpu::BufferFlags::kShaderResource, 1, 16ull << 20};
    MirroredBuffer<uint32_t> indices{gpu::BufferFlags::kShaderResource, 1, 16ull << 20};
    MirroredBuffer<SceneTransform> transforms{gpu::BufferFlags::kShaderResource, 512};
    MirroredBuffer<SceneTransform> prev_transforms{gpu::BufferFlags::kShaderResource, 512};
    unsigned vhv_count = 0;
    uint32_t coverage_samples = 1;
    MirroredBuffer<uint32_t> static_colors{gpu::BufferFlags::kShaderResource};
    MirroredBuffer<SceneBoneMatrix> bones{gpu::BufferFlags::kShaderResource};
    MirroredBuffer<SceneBoneMatrix> prev_bones{gpu::BufferFlags::kShaderResource};
    MotionHistory<SceneTransform, SceneBoneMatrix> motion_history;
    // False while a secondary view (the water reflection) updates the entities: it renders no
    // velocity and must leave the main view's previous poses alone.
    bool track_motion = true;
    MirroredBuffer<AmbientCubeColorData> ambient_cubes{gpu::BufferFlags::kShaderResource, 512};
    MirroredBuffer<SceneLight> lights{gpu::BufferFlags::kShaderResource};
    // ShadowMatrix[0..3] are sun cascades. The remaining slots describe the
    // projections of the resident local lights, six per cube, which point at
    // atlas tiles. Slot zero in local_bindings is the unshadowed sentinel.
    static constexpr uint32_t kLocalTiles = 128;
    static constexpr uint32_t kLocalSlots = 6 * kLocalTiles;
    static constexpr uint32_t kLocalResolution = 4096;
    static constexpr uint32_t kFlashlightResolution = 2048;
    static constexpr uint32_t kNoTile = 0xffffffffu;
    // faces == 0 still contributes static light. Keep disabled lights out of the grid sum entirely.
    static constexpr uint32_t kLocalDisabled = UINT32_MAX;
    static constexpr uint32_t kLocalCubeFlag = 1u << 16;  // LocalBinding.faces: low 16 bits are the first slot
    struct LocalFace
    {
        int16_t rect[4] = {};  // caster rectangle on the face grid, empty if rect[0] >= rect[2]
        int16_t x = 0, y = 0;  // atlas position in 128-texel cells
        int16_t level = -1;    // tile size 128 << level, -1 without a tile
        int16_t desired = -1;  // level before the atlas budget, with hysteresis
        float ratio = 0;       // max light / camera distance of the face's casters, sets the tile size
    };
    std::vector<LocalFace> local_faces;  // six per BSP light ID
    local_shadows::StaticProjectionCache local_projections;
    struct LocalBinding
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
    static_assert(sizeof(LocalBinding) == 72);
    MirroredBuffer<LocalBinding> local_bindings{gpu::BufferFlags::kShaderResource};
    std::map<std::tuple<float, float, float, int>, uint32_t> local_ids;
    std::vector<float> local_fades;
    uint32_t world_instance_count = 0;
    WorldPartition partition;
    WorldPartition::Id active_world = 0;
    // Parallel to instances on the CPU only. Geometry and GPU indices stay
    // stable when a different component is selected.
    std::vector<WorldPartition::Id> instance_worlds;

    // Tag the range just appended by one face, batch or model. Any gaps
    // left by model loaders without ownership information stay shared.
    void SetInstanceWorld(uint32_t first, WorldPartition::Id world)
    {
        if (!partition.Count())
            return;
        instance_worlds.resize(first);
        instance_worlds.resize(instances.Size(), world);
    }

    bool InActiveWorld(uint32_t index) const
    {
        return !active_world || index >= instance_worlds.size()
            || WorldPartition::Matches(active_world, instance_worlds[index]);
    }

    gpu::BufferPtr light_grid, grid_staging;
    gpu::ImagePtr local_atlas, local_static_atlas;
    local_shadows::StaticDepthCache local_static_depth;
    gpu::ImagePtr flashlight_depth;  // created on first use
    uint32_t flashlight_slot = 0;    // its matrix, after the CSM and local slots
    bool has_light_grid = false;
    MirroredBuffer<ShadowMatrix> shadow_matrices{gpu::BufferFlags::kShaderResource};
    MirroredBuffer<RenderInstance> instances{gpu::BufferFlags::kShaderResource, 512};
    MirroredBuffer<Material> materials{gpu::BufferFlags::kShaderResource};
    LightmapAtlas lightmap_atlas;
    MirroredBuffer<FaceLightmap> face_lightmaps{gpu::BufferFlags::kShaderResource};
    gpu::BufferPtr light_styles;
    gpu::BufferPtr runtime_lights;
    gpu::ImagePtr fallback_lightmap_texture;
    gpu::ImagePtr fallback_shadowmap_texture;
    gpu::ImagePtr lightmap_texture;
    gpu::ImagePtr no_sun_texture, bounce_texture;
    std::vector<gpu::ImagePtr> shadowmap_textures;
    struct CasterBounds
    {
        Vector center{0,0,0};
        Vector extent{0,0,0};
    };
    std::vector<CasterBounds> static_casters;
    // Instances [0, static_instance_count) are the world and static props; the rest are rebuilt every frame.
    uint32_t static_instance_count = 0;
    // StaticInstanceOrder (instanced_draws.h): the static instances with equal geometry and material
    // adjacent, built for static_order_count instances.
    std::vector<uint32_t> static_order;
    uint32_t static_order_count = UINT32_MAX;
    // World faces with SURF_SKY: a sun ray that reaches one sees the sky (VRAD's TestLine_DoesHitSky).
    std::vector<Vector> sky_triangles;
    std::vector<WorldPartition::Id> sky_worlds; // one per triangle
    // light_environment SunSpreadAngle in degrees (VRAD's -softsun / g_SunAngularExtent).
    float sun_spread_angle = 0.0f;
    float min_world_light = 1.0f / 256.0f;
    std::vector<ReflectionProbe> reflection_probes;
    std::string default_cubemap;
    struct SkyFace
    {
        float u[3];
        uint32_t texture;
        float v[3];
        float exposure;
    };
    std::array<SkyFace, 6> sky_faces{};
    float sky_exposure = 1.0f;

    void Reset()
    {
        vertices.Reset();
        indices.Reset();
        transforms.Reset();
        prev_transforms.Reset();
        bones.Reset();
        prev_bones.Reset();
        motion_history = {};
        vhv_count = 0;
        static_colors.Reset();
        ambient_cubes.Reset();
        lights.Reset();
        shadow_matrices.Reset();
        local_bindings.Reset();
        local_ids.clear();
        local_fades.clear();
        local_faces.clear();
        local_projections = {};
        world_instance_count = 0;
        partition = {};
        active_world = 0;
        instance_worlds.clear();
        sky_worlds.clear();
        light_grid.reset();
        grid_staging.reset();
        local_atlas.reset();
        local_static_atlas.reset();
        local_static_depth = {};
        flashlight_depth.reset();
        flashlight_slot = 0;
        has_light_grid = false;
        instances.Reset();
        materials.Reset();
        face_lightmaps.Reset();
        light_styles.reset();
        runtime_lights.reset();
        lightmap_atlas = {};
        fallback_lightmap_texture.reset();
        fallback_shadowmap_texture.reset();
        lightmap_texture.reset();
        no_sun_texture.reset();
        bounce_texture.reset();
        shadowmap_textures.clear();
        static_casters.clear();
        static_instance_count = 0;
        static_order.clear();
        static_order_count = UINT32_MAX;
        sky_triangles.clear();
        sun_spread_angle = 0.0f;
        reflection_probes.clear();
        default_cubemap.clear();
        sky_faces = {};
    }

    void EnsureFallbackTextures(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts);
};
