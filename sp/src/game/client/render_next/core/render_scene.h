#pragma once

#include "lightmap.h"
#include "material.h"
#include "motion_history.h"
#include "render_types.h"
#include "shadow_resources.h"
#include "world_partition.h"
#include "../backend/mirrored_buffer.h"
#include "../tasks/shadows/local_shadow_cache.h"
#include "../tasks/shadows/sun_cascades.h"

#include "gpu_command_buffer.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <array>
#include <string>
#include <unordered_map>
#include <map>
#include <tuple>
#include <vector>

struct RenderScene
{
    static constexpr uint32_t kMaxShadowmaps = sun_csm::count;
    static constexpr uint32_t kShadowmapResolution = sun_csm::resolution;

    // Also read by the ray traced sun shadows for the texture coordinates of alpha-tested hits.
    // Chunked: the static geometry of a large map is hundreds of MB on the CPU.
    // Grows by 64K vertices: flexed models end it with vertices rebuilt every frame.
    MirroredBuffer<Vertex> vertices{gpu::BufferFlags::kShaderResource, 1u << 16, 16ull << 20};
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
    MirroredBuffer<LocalShadowBinding> local_bindings{gpu::BufferFlags::kShaderResource};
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
    // Lights moved or reshaped since the load (the light editor): their depth cubes, grid cells
    // and static prop projections are rebuilt from the edited LocalSource, one light per frame.
    std::vector<uint32_t> edited_lights;     // LocalSource::id, waiting
    std::vector<uint32_t> edited_light_ids;  // every light edited in this level, queued again on a lightmap reload
    uint32_t light_cube_slot = 0;         // six shadow matrices for a depth cube, after the flashlight
    // CPU copies of the light grid, which starts at word light_grid_base of light_grid, and of the
    // depth records (LightmapAtlas::static_depths), which the edits rewrite. Empty without a grid.
    std::vector<uint32_t> light_grid_cpu, light_depth_records;
    uint32_t light_grid_base = 0, light_grid_capacity = 0;  // words; the buffer holds base + capacity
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

    // Changes with every level load (Reset), also of the same map: the light editor's edits belong
    // to one load.
    uint32_t level_serial = 0;

    void Reset()
    {
        static uint32_t loads = 0;
        level_serial = ++loads;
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
        edited_lights.clear();
        edited_light_ids.clear();
        light_cube_slot = 0;
        light_grid_cpu.clear();
        light_depth_records.clear();
        light_grid_base = light_grid_capacity = 0;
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
