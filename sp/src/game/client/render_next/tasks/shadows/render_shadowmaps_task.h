#pragma once

#include "../../core/render_task.h"
#include "../../backend/instanced_draws.h"
#include "../../backend/render_backend.h"

#include "gpu_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"
#include "mathlib/vmatrix.h"

#include <vector>

class TextureTable;
struct RenderScene;

class RenderShadowmapsTask final : public RenderTask
{
public:
    struct Modes
    {
        bool sun = false;
        bool local = false;
    };
    // The shadow maps the scene supports when they are requested: the sun's cascades need its one
    // sun and the .nosun lightmap layer, the local shadow atlas the light grid.
    static Modes SelectModes(RenderScene const& scene, bool requested, bool local_requested);

    void Initialize(gpu::DevicePtr const& device, RenderScene const& scene, TextureTable const& texture_table);
    void UpdateSceneBindings(RenderScene const& scene, TextureTable const& texture_table);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;
    // A level change: drops the depth cube state of the old level.
    void ResetLevel();

private:
    // An edited light's depth cube (RenderScene::edited_lights): six faces rendered this frame,
    // packed into its LightmapAtlas::static_depths words and read back for the grid next frame.
    struct LightCube
    {
        bool active = false;
        uint32_t light = 0;   // LocalSource::id
        uint32_t offset = 0;  // first word of the cube in the light grid buffer
        uint32_t edge = 0;
        Vector origin;        // of the cube
        Vector direction;
    };
    LightCube BeginLightCube(RenderTaskContext& context);
    void PackLightCube(RenderTaskContext& context, LightCube const& cube);

    gpu::GraphicsPipelinePtr pipeline_;
    gpu::DescriptorSetPtr descriptor_set_;
    // Every shadow target's instanced draws and the id buffer bound to t16.
    InstancedDrawList draws_;
    gpu::Buffer const* bound_ids_ = nullptr;
    gpu::SamplerPtr texture_sampler_;
    gpu::ComputePipelinePtr cube_pipeline_;
    gpu::DescriptorSetPtr cube_set_;
    gpu::ImagePtr cube_depth_;  // six faces side by side
    uint32_t cube_depth_edge_ = 0;
    gpu::BufferPtr cube_words_;
    // RenderScene::sky_triangles, rasterized into the cube: vrad_rt's rays stop at them, the
    // world batches have none.
    gpu::GraphicsPipelinePtr sky_pipeline_;
    gpu::DescriptorSetPtr sky_set_;
    gpu::BufferPtr cube_sky_, cube_sky_staging_;
    uint32_t cube_sky_vertices_ = 0;
    bool cube_sky_uploaded_ = false;
    BufferReadback cube_readback_;
    LightCube cube_pending_;  // recorded in the last submitted frame
};
