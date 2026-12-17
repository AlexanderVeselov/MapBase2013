#pragma once

#include "../core/render_task.h"
#include "../backend/instanced_draws.h"

#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"

class TextureTable;
struct RenderScene;

class DrawSceneTask final : public RenderTask
{
public:
    enum class PassType
    {
        kOpaque,
        kTranslucent
    };

    void Initialize(gpu::DevicePtr const& device, gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
        PassType pass_type);
    void UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene, TextureTable const& texture_table);
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;

private:
    struct Pipelines
    {
        gpu::GraphicsPipelinePtr pipeline;
        gpu::GraphicsPipelinePtr nocull;
        gpu::GraphicsPipelinePtr additive;
        gpu::GraphicsPipelinePtr additive_nocull;
        gpu::GraphicsPipelinePtr decal;
        gpu::GraphicsPipelinePtr decal_additive;
        gpu::GraphicsPipelinePtr decal_modulate;
        // Translucent pass: the detail sprites, blended without culling.
        gpu::GraphicsPipelinePtr detail;
        // Translucent pass: the water surfaces, first the refraction and reflection pass, which
        // writes depth, then the envmap pass over it, blended or (with $forcecheap) opaque.
        gpu::GraphicsPipelinePtr water;
        gpu::GraphicsPipelinePtr water_cheap;
        gpu::GraphicsPipelinePtr water_cheap_opaque;
        // Opaque pass: depth prepass with the alpha test only.
        gpu::GraphicsPipelinePtr depth;
        gpu::GraphicsPipelinePtr depth_nocull;
    };

    // hdr: the RGBA16F scene target of r_rendernext_hdr, built on first use.
    void CreatePipelines(bool hdr);
    void DrawDetailQuads(RenderTaskContext& context, gpu::GraphicsPipelinePtr const& pipeline);

private:
    gpu::Device* device_ = nullptr;
    PassType pass_type_ = PassType::kOpaque;
    Pipelines pipelines_[2];
    gpu::DescriptorSetPtr descriptor_set_;
    // The depth prepass reads a subset of the scene bindings.
    gpu::DescriptorSetPtr depth_descriptor_set_;
    gpu::SamplerPtr texture_sampler_;
    gpu::SamplerPtr lightmap_sampler_;
    gpu::SamplerPtr shadowmap_sampler_;
    gpu::Image* bound_sun_visibility_ = nullptr;
    gpu::Image* bound_reflection_ = nullptr;
    // The water reflection and refraction bound to t7 and t8 of space 3.
    // The water pipelines' scene bindings ([0] the refraction and reflection pass, [1] the envmap
    // pass) with the water reflection and refraction bound to t7 and t8 of space 3.
    gpu::DescriptorSetPtr water_descriptor_sets_[2];
    gpu::Buffer const* bound_water_ids_[2] = {};
    gpu::Image* bound_water_images_[2][2] = {};
    // This pass's instanced draws and the id buffer bound to t16.
    InstancedDrawList draws_;
    gpu::Buffer const* bound_ids_ = nullptr;
    gpu::Buffer const* bound_depth_ids_ = nullptr;
    // The detail pipeline's scene bindings and its quads (t17).
    gpu::DescriptorSetPtr detail_descriptor_set_;
    gpu::BufferPtr detail_buffer_;
    gpu::BufferPtr detail_staging_buffer_;
    gpu::Buffer const* bound_detail_buffer_ = nullptr;
};
