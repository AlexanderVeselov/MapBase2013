#pragma once

#include "render_graph.h"
#include "../source_adapter/source_texture_manager.h"

#include "gpu_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"

#include <radeonrays.h>

#include <vector>

// r_dynamic_shadows 2 (experimental): ray traced sun shadows in a separate pass, intersected by
// RadeonRays' DX12 compute backend (the client is 32-bit, where D3D12 exposes no DXR).
//   1. A depth prepass with the opaque pass's shaders and alpha test writes world positions and plane
//      normals of the visible surfaces.
//   2. For each ray of a pixel, rt_sun_rays.cs aims a ray at a point on the sun's disk (SunSpreadAngle).
//      RadeonRays finds the closest hits in two BVHs: the static casters with the sky faces, and this
//      frame's dynamic casters. rt_sun_resolve.cs alpha tests the hits and continues rays through
//      transparent texels for a few rounds.
//   3. rt_sun_finalize.cs writes the fraction of rays that reached the sun, which the opaque pass
//      reads instead of the cascaded shadow maps.
class RtSunShadowsTask final : public RenderTask
{
public:
    ~RtSunShadowsTask() override;

    void Initialize(gpu::DevicePtr const& device);
    void UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
        SourceTextureManager const& texture_manager);
    void Reset();
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;
    // False once RadeonRays failed; RenderNext then keeps the shadow maps.
    bool IsAvailable() const { return !rr_failed_; }

    // Matches RtTriangle in rt_sun_common.hlsli. RadeonRays reads v0, v1, v2 as vertices with a
    // 16 byte stride.
    struct Triangle
    {
        float v0[3];
        uint32_t material_index;
        float v1[3];
        uint32_t vertex_offset;
        float v2[3];
        uint32_t first_index;
    };
    static_assert(sizeof(Triangle) == 48, "RtSunShadowsTask::Triangle must match HLSL");

private:
    // A GPU buffer RadeonRays can address.
    struct RrBuffer
    {
        gpu::BufferPtr buffer;
        RRDevicePtr ptr = nullptr;
    };
    // Triangles and their RadeonRays BVH.
    struct Geometry
    {
        std::vector<Triangle> triangles;
        RrBuffer triangle_buffer;
        RrBuffer bvh;
        uint32_t built_count = 0;
    };

    bool EnsureContext();
    void DestroyRadeonRays();
    void EnsureBuffer(RrBuffer& buffer, size_t size, uint32_t stride);
    void ReleaseBuffer(RrBuffer& buffer);
    void EnsureTargets(RenderTaskContext& context);
    void AppendTriangles(RenderScene const& scene, RenderInstance const& instance, std::vector<Vector> const* positions,
        std::vector<Triangle>& out);
    void CollectStatic(RenderScene const& scene, std::vector<uint32_t> const& casters);
    void CollectDynamic(RenderScene const& scene, uint32_t static_count);
    void BuildGeometry(RenderTaskContext& context, Geometry& geometry, bool fast);
    void DrawPrepass(RenderTaskContext& context);
    void Trace(RenderTaskContext& context);

    gpu::Device* device_ = nullptr;
    gpu::GraphicsPipelinePtr prepass_pipeline_;
    gpu::GraphicsPipelinePtr prepass_nocull_pipeline_;
    gpu::DescriptorSetPtr prepass_set_;
    gpu::ComputePipelinePtr rays_pipeline_;
    gpu::DescriptorSetPtr rays_set_;
    gpu::ComputePipelinePtr resolve_pipeline_;
    gpu::DescriptorSetPtr resolve_set_;
    gpu::ComputePipelinePtr finalize_pipeline_;
    gpu::DescriptorSetPtr finalize_set_;
    gpu::SamplerPtr texture_sampler_;

    gpu::ImagePtr positions_;
    gpu::ImagePtr normals_;
    gpu::ImagePtr depth_;
    gpu::ImagePtr visibility_;

    RRContext rr_context_ = nullptr;
    bool rr_failed_ = false;
    // The stream wrapping last frame's command list, released once that list has run.
    RRCommandStream rr_stream_ = nullptr;
    // One ray, its two hits and its state per pixel.
    RrBuffer rays_;
    RrBuffer static_hits_;
    RrBuffer dynamic_hits_;
    RrBuffer trace_scratch_;
    gpu::BufferPtr ray_state_;
    gpu::BufferPtr lit_count_;
    RrBuffer build_scratch_;
    RrBuffer identity_indices_;
    uint32_t identity_index_count_ = 0;

    // World, static props and sky faces, rebuilt when the static casters change.
    std::vector<uint32_t> static_casters_;
    bool static_collected_ = false;
    Geometry static_;
    // Moving props and animated models in world space, rebuilt every frame.
    Geometry dynamic_;
    bool static_has_alpha_ = false;
    bool has_alpha_triangles_ = false;

    std::vector<gpu::BufferPtr> uploads_;
    uint32_t frame_index_ = 0;
    bool bindings_ready_ = false;
};
