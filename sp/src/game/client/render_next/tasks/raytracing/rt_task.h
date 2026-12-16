#pragma once

#include "../../core/render_task.h"
#include "../../backend/instanced_draws.h"

#include "gpu_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_sampler.hpp"

#include <radeonrays.h>

#include <array>
#include <vector>

class SourceTextureManager;
struct RenderScene;

// Experimental ray traced passes, intersected by RadeonRays' DX12 compute backend (the client is
// 32-bit, where D3D12 exposes no DXR). RadeonRays finds the closest hits in two BVHs: the static
// casters with the sky faces, and this frame's dynamic casters; rt_resolve.cs alpha tests the hits and
// continues rays through transparent texels for a few rounds.
//   A depth prepass with the opaque pass's shaders and alpha test writes world positions, plane normals
//   and envmap reflection directions of the visible surfaces.
//   r_dynamic_shadows 2: rt_sun_rays.cs aims each ray of a pixel at a point on the sun's disk
//   (SunSpreadAngle); rt_sun_finalize.cs writes the fraction that reached the sun, which the opaque
//   pass reads instead of the cascaded shadow maps.
//   r_rendernext_rt_reflections: rt_reflect_rays.cs traces one mirror ray per reflective pixel;
//   rt_reflect_shade.cs shades the hits with ShadeSurface and static lighting, and the opaque pass
//   reads them instead of the cubemaps.
class RayTracingTask final : public RenderTask
{
public:
    ~RayTracingTask() override;

    void Initialize(gpu::DevicePtr const& device);
    void UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
        SourceTextureManager const& texture_manager);
    void Reset();
    char const* GetName() const override;
    void Execute(RenderTaskContext& context) override;
    // False once RadeonRays failed; RenderNext then keeps the shadow maps and cubemaps.
    bool IsAvailable() { return bindings_ready_ && EnsureContext(); }

    // Matches RtTriangle in rt_common.hlsli. RadeonRays reads v0, v1, v2 as vertices with a 16 byte
    // stride.
    struct Triangle
    {
        float v0[3];
        uint32_t instance_index;
        float v1[3];
        uint32_t first_index;
        float v2[3];
        uint32_t flags;
    };
    static_assert(sizeof(Triangle) == 48, "RayTracingTask::Triangle must match HLSL");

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
    // skip: sorted triangles (by scene vertex) to leave out; casters: those that block the sun whatever
    // their instance's visibility (the world's faces).
    void AppendTriangles(RenderScene const& scene, uint32_t instance_index, std::vector<Vector> const* positions,
        std::vector<Triangle>& out, std::vector<std::array<uint32_t, 3>> const* skip = nullptr,
        std::vector<std::array<uint32_t, 3>> const* casters = nullptr);
    void CollectStatic(RenderScene const& scene, std::vector<uint32_t> const& casters);
    void CollectDynamic(RenderScene const& scene, uint32_t static_count);
    void BuildGeometry(RenderTaskContext& context, Geometry& geometry, bool fast);
    void DrawPrepass(RenderTaskContext& context);
    void PrepareTrace(RenderTaskContext& context);
    // Intersection and resolve rounds for the rays in rays_ (rt_resolve.cs g_mode).
    void TraceRounds(RenderTaskContext& context, uint32_t mode);
    void TraceShadows(RenderTaskContext& context);
    void TraceReflections(RenderTaskContext& context);

    gpu::Device* device_ = nullptr;
    gpu::GraphicsPipelinePtr prepass_pipeline_;
    gpu::GraphicsPipelinePtr prepass_nocull_pipeline_;
    gpu::DescriptorSetPtr prepass_set_;
    InstancedDrawList prepass_draws_;
    gpu::Buffer const* bound_prepass_ids_ = nullptr;
    gpu::ComputePipelinePtr rays_pipeline_;
    gpu::DescriptorSetPtr rays_set_;
    gpu::ComputePipelinePtr resolve_pipeline_;
    gpu::DescriptorSetPtr resolve_set_;
    gpu::ComputePipelinePtr finalize_pipeline_;
    gpu::DescriptorSetPtr finalize_set_;
    gpu::ComputePipelinePtr reflect_rays_pipeline_;
    gpu::DescriptorSetPtr reflect_rays_set_;
    gpu::ComputePipelinePtr reflect_shade_pipeline_;
    gpu::DescriptorSetPtr reflect_shade_set_;
    gpu::SamplerPtr texture_sampler_;
    gpu::SamplerPtr lightmap_sampler_;
    gpu::SamplerPtr shadowmap_sampler_;

    gpu::ImagePtr positions_;
    gpu::ImagePtr normals_;
    gpu::ImagePtr reflection_directions_;
    gpu::ImagePtr raster_ids_;
    gpu::ImagePtr depth_;
    gpu::ImagePtr visibility_;
    gpu::ImagePtr reflection_;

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
    gpu::BufferPtr hit_records_;
    RrBuffer build_scratch_;
    RrBuffer identity_indices_;
    uint32_t identity_index_count_ = 0;

    // World, static props and sky faces, rebuilt when the static casters change.
    std::vector<uint32_t> static_casters_;
    bool static_collected_ = false;
    uint16_t static_world_ = 0;
    Geometry static_;
    // Moving props and animated models in world space, rebuilt every frame.
    Geometry dynamic_;
    bool static_has_alpha_ = false;
    bool has_alpha_triangles_ = false;

    std::vector<gpu::BufferPtr> uploads_;
    uint32_t frame_index_ = 0;
    bool bindings_ready_ = false;
};
