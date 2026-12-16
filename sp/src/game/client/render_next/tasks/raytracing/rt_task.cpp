#include "cbase.h"
#include "rt_task.h"
#include "../../core/render_task_context.h"
#include "../../backend/render_backend.h"
#include "../../source_adapter/materials/source_texture_manager.h"
#include "../../core/render_scene.h"

#include "rt_radeonrays_interop.h"
#include "gpu_device.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <stdexcept>

static ConVar r_dynamic_shadows_rt_cone("r_dynamic_shadows_rt_cone", "-1", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: sun angular radius in degrees. -1 uses the map's light_environment SunSpreadAngle.");
static ConVar r_dynamic_shadows_rt_rays("r_dynamic_shadows_rt_rays", "4", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: rays per pixel across the sun's disk (one when the sun is a point).", true, 1.0f, true, 64.0f);
static ConVar r_dynamic_shadows_rt_alphatest("r_dynamic_shadows_rt_alphatest", "1", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: test alpha-tested casters against their texture alpha.", true, 0.0f, true, 1.0f);
static ConVar r_rendernext_rt_reflections_debug("r_rendernext_rt_reflections_debug", "0", 0,
    "r_rendernext_rt_reflections: trace rays from the camera instead. 1 = show their shaded hits, "
    "2 = compare their hits with the rasterizer (green: same instance, yellow: same material only, "
    "red: other material, blue: miss). 3 = check the reflection hits' triangles against the instance table "
    "(green: consistent, yellow: instance not drawn, red: triangle outside its instance, purple: no such "
    "instance, blue: miss). 4 = the reflection hits' lighting (red: lightmap, green: vertex colors, "
    "blue: ambient cube, white: lighting data out of range).", true, 0.0f, true, 4.0f);
static ConVar r_dynamic_shadows_rt_alpha_layers("r_dynamic_shadows_rt_alpha_layers", "4", FCVAR_ARCHIVE,
    "Ray traced shadows and reflections: transparent texels and surfaces not counted this frame a ray may "
    "pass (shadow rays still pending then count as shadowed, reflection rays keep the cubemap).",
    true, 1.0f, true, 16.0f);

namespace
{
constexpr uint32_t kMaxMaterialTextures = SourceTextureManager::kTextureLimit;
constexpr uint32_t kMaxShadowmaps = 4;
// RtTriangle flags and markers, as in rt_common.hlsli.
constexpr uint32_t kTriangleAlphaTest = 1;
constexpr uint32_t kTriangleSky = 2;
constexpr uint32_t kTriangleWorldCaster = 4;
constexpr uint32_t kNoInstance = 0xFFFFFFFFu;
constexpr uint32_t kRrRaySize = 32;
constexpr uint32_t kRrHitSize = 16;
constexpr uint32_t kHitRecordSize = 16;
// rt_resolve.cs g_mode
constexpr uint32_t kResolveShadow = 0;
constexpr uint32_t kResolveReflection = 1;

// Opaque surfaces the rays may reach, whatever this frame's visibility: static props switch between
// drawn and shadow-only as they enter and leave the view, so rt_resolve.cs decides per frame from the
// instance table which hits count. World faces draw as kColorOnly instances and cast through
// merged kShadowOnly batches per world. CollectStatic keeps the faces, marked as casters,
// and only the batches' invisible casters.
bool IsTraced(RenderScene const& scene, RenderInstance const& instance)
{
    if (instance.index_count < 3 || instance.material_index >= scene.materials.Size())
        return false;
    if (instance.is_visible == RenderInstance::kDecal)
        return false;
    return scene.materials[instance.material_index].blend == Material::kOpaque;
}

// A triangle by its vertices in the scene's vertex buffer, independent of the instance it is drawn in.
using TriangleKey = std::array<uint32_t, 3>;

TriangleKey MakeTriangleKey(RenderScene const& scene, RenderInstance const& instance, uint32_t first_index)
{
    TriangleKey key;
    for (int corner = 0; corner < 3; ++corner)
        key[corner] = instance.vertex_offset + scene.indices[instance.index_offset + first_index + corner];
    std::sort(key.begin(), key.end());
    return key;
}

bool IsSkinned(RenderInstance const& instance)
{
    return instance.bone_count > 0 && instance.bone_offset != RenderInstance::kInvalidBoneOffset;
}

// SceneTransform and SceneBoneMatrix are row-vector: world = p * m.
template<typename Matrix>
Vector TransformPoint(Matrix const& m, Vector const& p)
{
    Vector out;
    for (int axis = 0; axis < 3; ++axis)
        out[axis] = p.x * m.m[0][axis] + p.y * m.m[1][axis] + p.z * m.m[2][axis] + m.m[3][axis];
    return out;
}

void TryBind(std::function<void()> const& bind)
{
    // The prepass reflects only what survives dead code elimination of ShadeSurface.
    try
    {
        bind();
    }
    catch (std::runtime_error const&)
    {
    }
}

// The buffers RadeonRays touches stay in UNORDERED_ACCESS; the shaders here access them as RW buffers.
void ToUnorderedAccess(gpu::CommandBuffer& cmd_buffer, gpu::BufferPtr const& buffer)
{
    rt_radeonrays::ToUnorderedAccess(cmd_buffer, *buffer);
}

void UavBarrier(gpu::CommandBuffer& cmd_buffer)
{
    rt_radeonrays::UavBarrier(cmd_buffer);
}

size_t AlignUp(size_t value, size_t alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}
}

RayTracingTask::~RayTracingTask()
{
    DestroyRadeonRays();
}

void RayTracingTask::Initialize(gpu::DevicePtr const& device)
{
    device_ = device.get();

    gpu::GraphicsPipelineDesc prepass_desc;
    prepass_desc.vs_filename = "render_scene.vs";
    prepass_desc.ps_filename = "rt_prepass.ps";
    prepass_desc.cull_mode = gpu::CullMode::kBack;
    prepass_desc.color_attachment_formats = {gpu::ImageFormat::kRGBA32_Float, gpu::ImageFormat::kRGBA16_Float,
        gpu::ImageFormat::kRGBA16_Float, gpu::ImageFormat::kRG32_UInt};
    prepass_desc.depth_enabled = true;
    prepass_desc.depth_write_enabled = true;
    prepass_desc.depth_attachment_format = gpu::ImageFormat::kR32_Typeless;
    prepass_pipeline_ = device->CreateGraphicsPipeline(prepass_desc);
    prepass_desc.cull_mode = gpu::CullMode::kNone;
    prepass_nocull_pipeline_ = device->CreateGraphicsPipeline(prepass_desc);
    prepass_set_ = prepass_pipeline_->CreateDescriptorSet();

    rays_pipeline_ = device->CreateComputePipeline("rt_sun_rays.cs");
    rays_set_ = rays_pipeline_->CreateDescriptorSet();
    resolve_pipeline_ = device->CreateComputePipeline("rt_resolve.cs");
    resolve_set_ = resolve_pipeline_->CreateDescriptorSet();
    finalize_pipeline_ = device->CreateComputePipeline("rt_sun_finalize.cs");
    finalize_set_ = finalize_pipeline_->CreateDescriptorSet();
    reflect_rays_pipeline_ = device->CreateComputePipeline("rt_reflect_rays.cs");
    reflect_rays_set_ = reflect_rays_pipeline_->CreateDescriptorSet();
    reflect_shade_pipeline_ = device->CreateComputePipeline("rt_reflect_shade.cs");
    reflect_shade_set_ = reflect_shade_pipeline_->CreateDescriptorSet();

    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.address_v = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.max_anisotropy = 8;
    texture_sampler_ = device->GetSampler(sampler_desc);

    // DrawSceneTask's samplers, for ShadeSurface at the reflection hits.
    gpu::SamplerDesc lightmap_sampler_desc;
    lightmap_sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    lightmap_sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    lightmap_sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    lightmap_sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    lightmap_sampler_ = device->GetSampler(lightmap_sampler_desc);

    gpu::SamplerDesc shadowmap_sampler_desc;
    shadowmap_sampler_desc.min_filter = gpu::SamplerFilter::kNearest;
    shadowmap_sampler_desc.mag_filter = gpu::SamplerFilter::kNearest;
    shadowmap_sampler_desc.address_u = gpu::SamplerAddressMode::kClampToEdge;
    shadowmap_sampler_desc.address_v = gpu::SamplerAddressMode::kClampToEdge;
    shadowmap_sampler_desc.address_w = gpu::SamplerAddressMode::kClampToEdge;
    shadowmap_sampler_desc.comparison_func = gpu::SamplerComparisonFunc::kLessEqual;
    shadowmap_sampler_ = device->GetSampler(shadowmap_sampler_desc);
}

void RayTracingTask::UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
    SourceTextureManager const& texture_manager)
{
    bindings_ready_ = false;
    if (!prepass_set_ || !scene.instances.GpuBuffer() || !scene.vertices.GpuBuffer())
        return;

    std::vector<gpu::ImageDescriptor> textures(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, textures);

    // The prepass runs the opaque pass's shaders, so it takes the same bindings (draw_scene_task.cpp).
    gpu::DescriptorSet& prepass = *prepass_set_;
    prepass.Clear();
    bound_prepass_ids_ = nullptr;
    TryBind([&] { prepass.BindBuffer(*camera_buffer, 0); });
    TryBind([&] { prepass.BindBuffer(*scene.transforms.GpuBuffer(), 1); });
    TryBind([&] { prepass.BindBuffer(*scene.instances.GpuBuffer(), 2); });
    TryBind([&] { prepass.BindBuffer(*scene.static_colors.GpuBuffer(), 3); });
    TryBind([&] { prepass.BindBuffer(*scene.bones.GpuBuffer(), 4); });
    TryBind([&] { prepass.BindBuffer(*scene.ambient_cubes.GpuBuffer(), 5); });
    TryBind([&] { prepass.BindBuffer(*scene.prev_transforms.GpuBuffer(), 6); });
    TryBind([&] { prepass.BindBuffer(*scene.prev_bones.GpuBuffer(), 13); });
    TryBind([&] { prepass.BindBuffer(*scene.lights.GpuBuffer(), 7); });
    TryBind([&] { prepass.BindBuffer(*scene.materials.GpuBuffer(), 8); });
    TryBind([&] { prepass.BindImageArray(textures, 0, 1); });
    TryBind([&] { prepass.BindSampler(*texture_sampler_, 0, 2); });

    gpu::DescriptorSet& resolve = *resolve_set_;
    resolve.Clear();
    resolve.BindBuffer(*camera_buffer, 12);
    resolve.BindBuffer(*scene.vertices.GpuBuffer(), 7);
    resolve.BindBuffer(*scene.indices.GpuBuffer(), 8);
    resolve.BindBuffer(*scene.materials.GpuBuffer(), 9);
    resolve.BindBuffer(*scene.instances.GpuBuffer(), 10);
    resolve.BindImageArray(textures, 0, 1);
    resolve.BindSampler(*texture_sampler_, 0, 2);
    texture_manager.BindMaterialSamplers(prepass);
    texture_manager.BindMaterialSamplers(resolve);

    // ShadeSurface at the reflection hits takes the opaque pass's bindings (DrawSceneTask).
    std::vector<gpu::ImageDescriptor> cubemaps(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, cubemaps, true);
    std::vector<gpu::ImageDescriptor> shadowmaps(kMaxShadowmaps);
    for (uint32_t i = 0; i < kMaxShadowmaps; ++i)
    {
        gpu::ImagePtr const& image = i < scene.shadowmap_textures.size() ? scene.shadowmap_textures[i]
            : scene.fallback_shadowmap_texture;
        if (image)
            shadowmaps[i].image = image.get();
    }
    gpu::ImagePtr const& placeholder = scene.fallback_lightmap_texture;
    gpu::DescriptorSet& shade = *reflect_shade_set_;
    shade.Clear();
    TryBind([&] { shade.BindBuffer(*camera_buffer, 0); });
    TryBind([&] { shade.BindBuffer(*scene.transforms.GpuBuffer(), 1); });
    TryBind([&] { shade.BindBuffer(*scene.instances.GpuBuffer(), 2); });
    TryBind([&] { shade.BindBuffer(*scene.static_colors.GpuBuffer(), 3); });
    TryBind([&] { shade.BindBuffer(*scene.ambient_cubes.GpuBuffer(), 5); });
    TryBind([&] { shade.BindBuffer(*scene.lights.GpuBuffer(), 7); });
    TryBind([&] { shade.BindBuffer(*scene.materials.GpuBuffer(), 8); });
    TryBind([&] { shade.BindBuffer(*scene.shadow_matrices.GpuBuffer(), 9); });
    TryBind([&] { shade.BindBuffer(*scene.face_lightmaps.GpuBuffer(), 10); });
    TryBind([&] { shade.BindBuffer(*scene.light_styles, 11); });
    TryBind([&] { shade.BindBuffer(*scene.runtime_lights, 12); });
    TryBind([&] { shade.BindBuffer(*scene.vertices.GpuBuffer(), 13); });
    TryBind([&] { shade.BindBuffer(*scene.indices.GpuBuffer(), 14); });
    TryBind([&] { shade.BindImageArray(textures, 0, 1); });
    TryBind([&] { shade.BindSampler(*texture_sampler_, 0, 2); });
    texture_manager.BindMaterialSamplers(shade);
    TryBind([&] { shade.BindSampler(*lightmap_sampler_, 1, 2); });
    TryBind([&] { shade.BindSampler(*shadowmap_sampler_, 2, 2); });
    TryBind([&] { shade.BindImage(*(scene.lightmap_texture ? scene.lightmap_texture : placeholder), 0, 3); });
    TryBind([&] { shade.BindImage(*(scene.no_sun_texture ? scene.no_sun_texture : placeholder), 1, 3); });
    // Hits read neither ray traced image (s_opaque_pixel is false there).
    TryBind([&] { shade.BindImage(*placeholder, 2, 3); });
    TryBind([&] { shade.BindImage(*placeholder, 3, 3); });
    TryBind([&] { shade.BindImageArray(shadowmaps, 0, 4); });
    TryBind([&] { shade.BindImageArray(cubemaps, 0, 5); });
    bindings_ready_ = true;
}

bool RayTracingTask::EnsureContext()
{
    if (rr_context_)
        return true;
    if (rr_failed_)
        return false;

    rrSetLogLevel(RR_LOG_LEVEL_ERROR);
    RRError const error = rt_radeonrays::CreateContext(*device_, &rr_context_);
    if (error != RR_SUCCESS)
    {
        rr_context_ = nullptr;
        rr_failed_ = true;
        Warning("RenderNext ray tracing: RadeonRays context creation failed (%d).\n", static_cast<int>(error));
        return false;
    }
    DevMsg("RenderNext ray tracing: RadeonRays DX12 context created.\n");
    return true;
}

void RayTracingTask::ReleaseBuffer(RrBuffer& buffer)
{
    if (buffer.ptr && rr_context_)
        rrReleaseDevicePtr(rr_context_, buffer.ptr);
    buffer.ptr = nullptr;
    buffer.buffer.reset();
}

void RayTracingTask::DestroyRadeonRays()
{
    for (RrBuffer* buffer : {&rays_, &static_hits_, &dynamic_hits_, &trace_scratch_, &build_scratch_, &identity_indices_,
             &static_.triangle_buffer, &static_.bvh, &dynamic_.triangle_buffer, &dynamic_.bvh})
        ReleaseBuffer(*buffer);
    static_.built_count = 0;
    dynamic_.built_count = 0;
    identity_index_count_ = 0;
    if (rr_stream_ && rr_context_)
        rrReleaseExternalCommandStream(rr_context_, rr_stream_);
    rr_stream_ = nullptr;
    if (rr_context_)
        rrDestroyContext(rr_context_);
    rr_context_ = nullptr;
}

void RayTracingTask::EnsureBuffer(RrBuffer& buffer, size_t size, uint32_t stride)
{
    size = AlignUp((std::max)(size, size_t(stride)), stride);
    if (buffer.buffer && buffer.buffer->GetSize() >= size)
        return;
    // A second BVH build can grow shared index/scratch storage while the
    // first build still references it in the unsubmitted command list.
    if (buffer.buffer)
        uploads_.push_back(buffer.buffer);
    ReleaseBuffer(buffer);
    buffer.buffer = device_->CreateBuffer(size, stride, gpu::BufferFlags::kShaderResource | gpu::BufferFlags::kStorage);
    if (rt_radeonrays::GetDevicePtr(rr_context_, *buffer.buffer, &buffer.ptr) != RR_SUCCESS)
        throw std::runtime_error("RadeonRays: rrGetDevicePtrFromD3D12Resource failed");
}

void RayTracingTask::Reset()
{
    bindings_ready_ = false;
    static_casters_.clear();
    static_collected_ = false;
    static_.triangles.clear();
    static_.built_count = 0;
    dynamic_.triangles.clear();
    dynamic_.built_count = 0;
    has_alpha_triangles_ = false;
    static_has_alpha_ = false;
    uploads_.clear();
}

char const* RayTracingTask::GetName() const
{
    return "RayTracing";
}

void RayTracingTask::EnsureTargets(RenderTaskContext& context)
{
    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    size_t const pixels = size_t(width) * height;
    EnsureBuffer(rays_, pixels * kRrRaySize, kRrRaySize);
    EnsureBuffer(static_hits_, pixels * kRrHitSize, kRrHitSize);
    EnsureBuffer(dynamic_hits_, pixels * kRrHitSize, kRrHitSize);
    size_t trace_scratch = 0;
    if (rrGetTraceMemoryRequirements(rr_context_, static_cast<uint32_t>(pixels), &trace_scratch) != RR_SUCCESS)
        throw std::runtime_error("RadeonRays: cannot determine trace scratch size");
    EnsureBuffer(trace_scratch_, trace_scratch, 4);
    if (!ray_state_ || ray_state_->GetSize() < pixels * 4)
    {
        gpu::BufferFlags const flags = gpu::BufferFlags::kShaderResource | gpu::BufferFlags::kStorage;
        ray_state_ = device_->CreateBuffer(pixels * 4, 4, flags);
        lit_count_ = device_->CreateBuffer(pixels * 4, 4, flags);
        hit_records_ = device_->CreateBuffer(pixels * kHitRecordSize, kHitRecordSize, flags);
    }

    if (visibility_ && visibility_->GetWidth() == width && visibility_->GetHeight() == height)
        return;
    for (gpu::ImagePtr const* image : {&positions_, &normals_, &reflection_directions_, &raster_ids_, &depth_, &visibility_, &reflection_})
        context.backend.image_layouts.erase(image->get());
    positions_ = device_->CreateImage(width, height, gpu::ImageFormat::kRGBA32_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kShaderResource);
    normals_ = device_->CreateImage(width, height, gpu::ImageFormat::kRGBA16_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kShaderResource);
    reflection_directions_ = device_->CreateImage(width, height, gpu::ImageFormat::kRGBA16_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kShaderResource);
    raster_ids_ = device_->CreateImage(width, height, gpu::ImageFormat::kRG32_UInt,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kShaderResource);
    reflection_ = device_->CreateImage(width, height, gpu::ImageFormat::kRGBA16_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kStorage | gpu::ImageFlags::kShaderResource);
    depth_ = device_->CreateImage(width, height, gpu::ImageFormat::kR32_Typeless,
        gpu::ImageFlags::kDepthStencil | gpu::ImageFlags::kShaderResource);
    visibility_ = device_->CreateImage(width, height, gpu::ImageFormat::kR16_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kStorage | gpu::ImageFlags::kShaderResource);
}

// World space triangles of an instance: through its transform, or positions when skinned.
void RayTracingTask::AppendTriangles(RenderScene const& scene, uint32_t instance_index,
    std::vector<Vector> const* positions, std::vector<Triangle>& out, std::vector<TriangleKey> const* skip,
    std::vector<TriangleKey> const* casters)
{
    RenderInstance const& instance = scene.instances[instance_index];
    SceneTransform const& transform = scene.transforms[instance.transform_index];
    bool const alpha = scene.materials[instance.material_index].alpha_test != 0;
    has_alpha_triangles_ |= alpha;
    uint32_t const index_count = instance.index_count / 3 * 3;
    for (uint32_t i = 0; i < index_count; i += 3)
    {
        Vector p[3];
        for (int corner = 0; corner < 3; ++corner)
        {
            uint32_t const index = scene.indices[instance.index_offset + i + corner];
            p[corner] = positions ? (*positions)[index]
                : TransformPoint(transform, scene.vertices[instance.vertex_offset + index].pos);
        }
        if (CrossProduct(p[1] - p[0], p[2] - p[0]).LengthSqr() <= 0.0f)
            continue;
        bool world_caster = false;
        if (skip || casters)
        {
            TriangleKey const key = MakeTriangleKey(scene, instance, i);
            if (skip && std::binary_search(skip->begin(), skip->end(), key))
                continue;
            world_caster = casters && std::binary_search(casters->begin(), casters->end(), key);
        }
        Triangle triangle;
        for (int axis = 0; axis < 3; ++axis)
        {
            triangle.v0[axis] = p[0][axis];
            triangle.v1[axis] = p[1][axis];
            triangle.v2[axis] = p[2][axis];
        }
        triangle.instance_index = instance_index;
        triangle.first_index = instance.index_offset + i;
        triangle.flags = (alpha ? kTriangleAlphaTest : 0u) | (world_caster ? kTriangleWorldCaster : 0u);
        out.push_back(triangle);
    }
}

void RayTracingTask::CollectStatic(RenderScene const& scene, std::vector<uint32_t> const& casters)
{
    static_casters_ = casters;
    static_world_ = scene.active_world;
    static_collected_ = true;
    has_alpha_triangles_ = false;
    static_.triangles.clear();
    static_.built_count = 0;

    // The world's merged shadow batch (kShadowOnly) repeats the faces it is built from (kColorOnly):
    // keep the faces, which cast through the batch, and the batch's remaining invisible casters.
    std::vector<TriangleKey> color_only;
    std::vector<TriangleKey> shadow_only;
    for (uint32_t index : casters)
    {
        RenderInstance const& instance = scene.instances[index];
        std::vector<TriangleKey>* keys = instance.is_visible == RenderInstance::kColorOnly ? &color_only
            : instance.is_visible == RenderInstance::kShadowOnly ? &shadow_only : nullptr;
        if (!keys)
            continue;
        for (uint32_t i = 0; i + 3 <= instance.index_count; i += 3)
            keys->push_back(MakeTriangleKey(scene, instance, i));
    }
    std::sort(color_only.begin(), color_only.end());
    std::sort(shadow_only.begin(), shadow_only.end());
    for (uint32_t index : casters)
    {
        uint32_t const visibility = scene.instances[index].is_visible;
        AppendTriangles(scene, index, nullptr, static_.triangles,
            visibility == RenderInstance::kShadowOnly ? &color_only : nullptr,
            visibility == RenderInstance::kColorOnly ? &shadow_only : nullptr);
    }
    size_t const caster_triangles = static_.triangles.size();

    // A ray that reaches a sky face first sees the sun.
    std::vector<Vector> const& sky = scene.sky_triangles;
    for (size_t i = 0; i + 2 < sky.size(); i += 3)
    {
        if (!WorldPartition::Matches(scene.active_world, scene.sky_worlds[i / 3]))
            continue;
        Triangle triangle = {};
        for (int axis = 0; axis < 3; ++axis)
        {
            triangle.v0[axis] = sky[i][axis];
            triangle.v1[axis] = sky[i + 1][axis];
            triangle.v2[axis] = sky[i + 2][axis];
        }
        triangle.instance_index = kNoInstance;
        triangle.flags = kTriangleSky;
        static_.triangles.push_back(triangle);
    }
    static_has_alpha_ = has_alpha_triangles_;
    DevMsg("RenderNext ray tracing: static geometry with %u caster and %u sky triangles.\n",
        static_cast<unsigned>(caster_triangles), static_cast<unsigned>(static_.triangles.size() - caster_triangles));
}

void RayTracingTask::CollectDynamic(RenderScene const& scene, uint32_t static_count)
{
    dynamic_.triangles.clear();
    dynamic_.built_count = 0;
    std::vector<Vector> skinned;
    for (uint32_t i = static_count; i < scene.instances.Size(); ++i)
    {
        RenderInstance const& instance = scene.instances[i];
        if (!scene.InActiveWorld(i) || !IsTraced(scene, instance))
            continue;
        if (!IsSkinned(instance))
        {
            AppendTriangles(scene, i, nullptr, dynamic_.triangles);
            continue;
        }
        // render_scene.vs skinning.
        uint32_t max_index = 0;
        for (uint32_t j = 0; j < instance.index_count; ++j)
            max_index = (std::max)(max_index, scene.indices[instance.index_offset + j]);
        skinned.assign(max_index + 1, vec3_origin);
        for (uint32_t v = 0; v <= max_index; ++v)
        {
            Vertex const& vertex = scene.vertices[instance.vertex_offset + v];
            Vector position(0, 0, 0);
            for (int k = 0; k < 4; ++k)
            {
                float const weight = vertex.bone_weights[k];
                uint32_t const bone = vertex.bone_indices[k];
                if (weight <= 0.0f || bone >= instance.bone_count)
                    continue;
                position += TransformPoint(scene.bones[instance.bone_offset + bone], vertex.pos) * weight;
            }
            skinned[v] = position;
        }
        AppendTriangles(scene, i, &skinned, dynamic_.triangles);
    }
}

void RayTracingTask::BuildGeometry(RenderTaskContext& context, Geometry& geometry, bool fast)
{
    uint32_t const count = static_cast<uint32_t>(geometry.triangles.size());
    if (count == 0 || geometry.built_count == count)
        return;
    geometry.built_count = 0;
    gpu::CommandBuffer& cmd_buffer = *context.backend.cmd_buffer;
    gpu::CommandBuffer& list = cmd_buffer;

    // The triangles, read by RadeonRays as vertices 3i, 3i+1, 3i+2 with an identity index buffer.
    size_t const size = size_t(count) * sizeof(Triangle);
    EnsureBuffer(geometry.triangle_buffer, size, sizeof(Triangle));
    gpu::BufferPtr staging = device_->CreateBuffer(size, 1, gpu::BufferFlags::kCpuAccess);
    std::memcpy(staging->Map(), geometry.triangles.data(), size);
    staging->Unmap();
    cmd_buffer.CopyBuffer(staging, 0, geometry.triangle_buffer.buffer, 0, size);
    uploads_.push_back(staging);

    if (identity_index_count_ < count * 3)
    {
        uint32_t const index_count = count * 3 + count * 3 / 2;
        std::vector<uint32_t> indices(index_count);
        for (uint32_t i = 0; i < index_count; ++i)
            indices[i] = i;
        EnsureBuffer(identity_indices_, index_count * sizeof(uint32_t), sizeof(uint32_t));
        gpu::BufferPtr index_staging = device_->CreateBuffer(index_count * sizeof(uint32_t), 1, gpu::BufferFlags::kCpuAccess);
        std::memcpy(index_staging->Map(), indices.data(), index_count * sizeof(uint32_t));
        index_staging->Unmap();
        cmd_buffer.CopyBuffer(index_staging, 0, identity_indices_.buffer, 0, index_count * sizeof(uint32_t));
        uploads_.push_back(index_staging);
        identity_index_count_ = index_count;
    }

    RRTriangleMeshPrimitive mesh = {};
    mesh.vertices = geometry.triangle_buffer.ptr;
    mesh.vertex_count = count * 3;
    mesh.vertex_stride = 16;
    mesh.triangle_indices = identity_indices_.ptr;
    mesh.triangle_count = count;
    mesh.index_type = RR_INDEX_TYPE_UINT32;
    RRGeometryBuildInput input = {};
    input.primitive_type = RR_PRIMITIVE_TYPE_TRIANGLE_MESH;
    input.primitive_count = 1;
    input.triangle_mesh_primitives = &mesh;
    RRBuildOptions options = {};
    options.build_flags = fast ? RR_BUILD_FLAG_BITS_PREFER_FAST_BUILD : 0;
    RRMemoryRequirements requirements = {};
    if (rrGetGeometryBuildMemoryRequirements(rr_context_, &input, &options, &requirements) != RR_SUCCESS)
        throw std::runtime_error("RadeonRays: rrGetGeometryBuildMemoryRequirements failed");
    EnsureBuffer(geometry.bvh, requirements.result_buffer_size, 4);
    EnsureBuffer(build_scratch_, requirements.temporary_build_buffer_size, 4);

    for (RrBuffer const* buffer : {&geometry.triangle_buffer, &identity_indices_, &geometry.bvh, &build_scratch_})
        ToUnorderedAccess(list, buffer->buffer);
    if (rrCmdBuildGeometry(rr_context_, RR_BUILD_OPERATION_BUILD, &input, &options, build_scratch_.ptr,
            geometry.bvh.ptr, rr_stream_) != RR_SUCCESS)
        throw std::runtime_error("RadeonRays: rrCmdBuildGeometry failed");
    UavBarrier(list);
    geometry.built_count = count;
}

void RayTracingTask::DrawPrepass(RenderTaskContext& context)
{
    RenderScene const& scene = context.scene;
    auto& commands = *context.backend.cmd_buffer;
    TransitionRenderImage(context.backend, positions_, gpu::ImageLayout::kRenderTarget);
    TransitionRenderImage(context.backend, normals_, gpu::ImageLayout::kRenderTarget);
    TransitionRenderImage(context.backend, reflection_directions_, gpu::ImageLayout::kRenderTarget);
    TransitionRenderImage(context.backend, raster_ids_, gpu::ImageLayout::kRenderTarget);
    TransitionRenderImage(context.backend, depth_, gpu::ImageLayout::kRenderTarget);
    commands.SetRenderTargets({positions_, normals_, reflection_directions_, raster_ids_}, depth_);
    commands.ClearImage(positions_, 0.0f, 0.0f, 0.0f, 0.0f);
    commands.ClearImage(normals_, 0.0f, 0.0f, 1.0f, 0.0f);
    commands.ClearImage(reflection_directions_, 0.0f, 0.0f, 0.0f, 0.0f);
    commands.ClearDepthImage(depth_, 1.0f);

    // DrawSceneTask's opaque selection; variant 1 is $nocull.
    prepass_draws_.Clear();
    ForEachInstanceGrouped(context.scene, 0, scene.instances.Size(), [&](uint32_t index)
    {
        RenderInstance const& instance = scene.instances[index];
        if (!scene.InActiveWorld(index) || instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
            || instance.is_visible == RenderInstance::kShadowOnly || instance.is_visible == RenderInstance::kDecal)
            return;
        Material const& material = scene.materials[instance.material_index];
        if (material.blend != Material::kOpaque || instance.color[3] < 1.0f)
            return;
        prepass_draws_.Add(index, instance, (material.flags & Material::kNoCull) ? 1u : 0u);
    });
    if (prepass_draws_.DrawCount() == 0)
        return;
    prepass_draws_.Sync(context.backend.device, commands);
    prepass_draws_.Bind(*prepass_set_, bound_prepass_ids_);
    commands.SetVertexBuffer(scene.vertices.GpuBuffer(), sizeof(Vertex));
    commands.SetIndexBuffer(scene.indices.GpuBuffer());
    for (uint32_t first = 0; first < prepass_draws_.DrawCount();)
    {
        auto const& pipeline = prepass_draws_[first].variant ? prepass_nocull_pipeline_ : prepass_pipeline_;
        uint32_t const end = prepass_draws_.VariantEnd(first);
        commands.BindPipeline(pipeline);
        commands.BindDescriptorSet(prepass_set_);
        prepass_draws_.RecordRange(context.backend, pipeline, prepass_set_, first, end);
        first = end;
    }
}

void RayTracingTask::PrepareTrace(RenderTaskContext& context)
{
    gpu::CommandBuffer& commands = *context.backend.cmd_buffer;
    bool const has_static = static_.built_count > 0;
    bool const has_dynamic = dynamic_.built_count > 0;

    TransitionRenderImage(context.backend, positions_, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, normals_, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, reflection_directions_, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, raster_ids_, gpu::ImageLayout::kShaderRead);
    for (gpu::BufferPtr const* buffer : {&rays_.buffer, &static_hits_.buffer, &dynamic_hits_.buffer, &trace_scratch_.buffer,
             &ray_state_, &lit_count_, &hit_records_})
        ToUnorderedAccess(commands, *buffer);
    for (Geometry const* geometry : {&static_, &dynamic_})
    {
        if (geometry->built_count > 0)
            ToUnorderedAccess(commands, geometry->triangle_buffer.buffer);
    }

    // Slots of a missing geometry get the other one's buffers; the shaders do not read them.
    Geometry const& static_or_dynamic = has_static ? static_ : dynamic_;
    Geometry const& dynamic_or_static = has_dynamic ? dynamic_ : static_;
    resolve_set_->BindBuffer(*rays_.buffer, 0);
    resolve_set_->BindBuffer(*ray_state_, 1);
    resolve_set_->BindBuffer(*lit_count_, 2);
    resolve_set_->BindBuffer(*static_hits_.buffer, 3);
    resolve_set_->BindBuffer(*dynamic_hits_.buffer, 4);
    resolve_set_->BindBuffer(*static_or_dynamic.triangle_buffer.buffer, 5);
    resolve_set_->BindBuffer(*dynamic_or_static.triangle_buffer.buffer, 6);
    resolve_set_->BindBuffer(*hit_records_, 11);

    // The geometry and instance buffers are reallocated as models stream in, without UpdateSceneBindings.
    RenderScene const& scene = context.scene;
    resolve_set_->BindBuffer(*scene.vertices.GpuBuffer(), 7);
    resolve_set_->BindBuffer(*scene.indices.GpuBuffer(), 8);
    resolve_set_->BindBuffer(*scene.materials.GpuBuffer(), 9);
    resolve_set_->BindBuffer(*scene.instances.GpuBuffer(), 10);
    if (context.rt_reflections)
    {
        reflect_shade_set_->BindBuffer(*scene.instances.GpuBuffer(), 2);
        reflect_shade_set_->BindBuffer(*scene.materials.GpuBuffer(), 8);
        reflect_shade_set_->BindBuffer(*scene.vertices.GpuBuffer(), 13);
        reflect_shade_set_->BindBuffer(*scene.indices.GpuBuffer(), 14);
    }
}

void RayTracingTask::TraceRounds(RenderTaskContext& context, uint32_t mode)
{
    gpu::CommandBuffer& commands = *context.backend.cmd_buffer;
    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    uint32_t const pixels = width * height;
    bool const has_static = static_.built_count > 0;
    bool const has_dynamic = dynamic_.built_count > 0;

    struct ResolveConstants
    {
        uint32_t width, height;
        uint32_t alpha_test;
        uint32_t has_static;
        uint32_t has_dynamic;
        uint32_t mode;
        uint32_t instance_count;
        uint32_t debug;
        uint32_t coverage_samples;
        float pixel_spread;
        float padding[2];
        Vector camera_origin;
    } resolve = {width, height, (mode == kResolveReflection || r_dynamic_shadows_rt_alphatest.GetBool()) ? 1u : 0u,
        has_static ? 1u : 0u,
        has_dynamic ? 1u : 0u, mode, context.scene.instances.Size(),
        static_cast<uint32_t>(r_rendernext_rt_reflections_debug.GetInt()), context.scene.coverage_samples,
        2.0f * context.tan_half_fov.x / (std::max)(width, 1u), {}, context.camera_origin};
    // Rays continue past transparent texels and past surfaces that do not count this frame: casters
    // that are not drawn for reflection rays, drawn surfaces that cast no shadow for shadow rays.
    uint32_t const rounds = static_cast<uint32_t>(r_dynamic_shadows_rt_alpha_layers.GetInt());

    for (uint32_t round = 0; round < rounds; ++round)
    {
        if (has_static
            && rrCmdIntersect(rr_context_, static_.bvh.ptr, RR_INTERSECT_QUERY_CLOSEST, rays_.ptr, pixels, nullptr,
                   RR_INTERSECT_QUERY_OUTPUT_FULL_HIT, static_hits_.ptr, trace_scratch_.ptr, rr_stream_) != RR_SUCCESS)
            throw std::runtime_error("RadeonRays: rrCmdIntersect failed");
        // Both intersections keep their traversal stacks in the same scratch buffer.
        if (has_static && has_dynamic)
            UavBarrier(commands);
        if (has_dynamic
            && rrCmdIntersect(rr_context_, dynamic_.bvh.ptr, RR_INTERSECT_QUERY_CLOSEST, rays_.ptr, pixels, nullptr,
                   RR_INTERSECT_QUERY_OUTPUT_FULL_HIT, dynamic_hits_.ptr, trace_scratch_.ptr, rr_stream_) != RR_SUCCESS)
            throw std::runtime_error("RadeonRays: rrCmdIntersect failed");
        UavBarrier(commands);

        // RadeonRays changed the pipeline and root signature; GpuApi's descriptor heaps stay bound.
        commands.BindPipeline(resolve_pipeline_);
        commands.BindDescriptorSet(resolve_set_);
        commands.SetRootConstants(&resolve, sizeof(resolve));
        commands.Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        UavBarrier(commands);
    }
}

void RayTracingTask::TraceShadows(RenderTaskContext& context)
{
    RenderScene const& scene = context.scene;
    gpu::CommandBuffer& commands = *context.backend.cmd_buffer;
    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    uint32_t const groups_x = (width + 7) / 8;
    uint32_t const groups_y = (height + 7) / 8;

    TransitionRenderImage(context.backend, visibility_, gpu::ImageLayout::kShaderReadWrite);
    rays_set_->BindImage(*positions_, 0);
    rays_set_->BindImage(*normals_, 1);
    rays_set_->BindBuffer(*rays_.buffer, 2);
    rays_set_->BindBuffer(*ray_state_, 3);
    rays_set_->BindBuffer(*lit_count_, 4);
    finalize_set_->BindBuffer(*lit_count_, 0);
    finalize_set_->BindImage(*visibility_, 1);

    struct RayConstants
    {
        Vector to_sun;
        float sun_extent;
        Vector tangent;
        uint32_t ray_count;
        Vector bitangent;
        uint32_t ray_index;
        uint32_t width, height;
        float max_distance;
        uint32_t frame_index;
        Vector camera_origin;
        float normal_offset;
    } rays = {};

    SceneLight const& sun = scene.lights[0];
    rays.to_sun = -Vector(sun.direction[0], sun.direction[1], sun.direction[2]);
    VectorNormalize(rays.to_sun);
    Vector axis = fabsf(rays.to_sun.z) < 0.95f ? Vector(0, 0, 1) : Vector(0, 1, 0);
    CrossProduct(rays.to_sun, axis, rays.tangent);
    VectorNormalize(rays.tangent);
    CrossProduct(rays.to_sun, rays.tangent, rays.bitangent);
    float const cone = r_dynamic_shadows_rt_cone.GetFloat() >= 0.0f ? r_dynamic_shadows_rt_cone.GetFloat()
        : scene.sun_spread_angle;
    // VRAD offsets the sun direction by sin(angle) times a random unit vector.
    rays.sun_extent = sinf(DEG2RAD(Clamp(cone, 0.0f, 89.0f)));
    rays.ray_count = rays.sun_extent > 0.0f ? static_cast<uint32_t>(r_dynamic_shadows_rt_rays.GetInt()) : 1u;
    rays.width = width;
    rays.height = height;
    rays.max_distance = 131072.0f;
    rays.frame_index = frame_index_++;
    rays.camera_origin = context.camera_origin;
    // Two pixel footprints at the surface's distance.
    rays.normal_offset = 4.0f * context.tan_half_fov.x / (std::max)(width, 1u);

    for (rays.ray_index = 0; rays.ray_index < rays.ray_count; ++rays.ray_index)
    {
        commands.BindPipeline(rays_pipeline_);
        commands.BindDescriptorSet(rays_set_);
        commands.SetRootConstants(&rays, sizeof(rays));
        commands.Dispatch(groups_x, groups_y, 1);
        UavBarrier(commands);
        TraceRounds(context, kResolveShadow);
    }

    struct FinalizeConstants
    {
        uint32_t width, height;
        uint32_t ray_count;
    } finalize = {width, height, rays.ray_count};
    commands.BindPipeline(finalize_pipeline_);
    commands.BindDescriptorSet(finalize_set_);
    commands.SetRootConstants(&finalize, sizeof(finalize));
    commands.Dispatch(groups_x, groups_y, 1);
    commands.StorageBarrier(visibility_);
    TransitionRenderImage(context.backend, visibility_, gpu::ImageLayout::kShaderRead);
    context.rt_sun_visibility = visibility_;
}

void RayTracingTask::TraceReflections(RenderTaskContext& context)
{
    gpu::CommandBuffer& commands = *context.backend.cmd_buffer;
    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    uint32_t const groups_x = (width + 7) / 8;
    uint32_t const groups_y = (height + 7) / 8;
    float const pixel_spread = 2.0f * context.tan_half_fov.x / (std::max)(width, 1u);

    TransitionRenderImage(context.backend, reflection_, gpu::ImageLayout::kShaderReadWrite);
    reflect_rays_set_->BindImage(*positions_, 0);
    reflect_rays_set_->BindImage(*normals_, 1);
    reflect_rays_set_->BindImage(*reflection_directions_, 2);
    reflect_rays_set_->BindBuffer(*rays_.buffer, 3);
    reflect_rays_set_->BindBuffer(*ray_state_, 4);
    reflect_rays_set_->BindBuffer(*hit_records_, 5);

    struct RayConstants
    {
        uint32_t width, height;
        float max_distance;
        float normal_offset;
        Vector camera_origin;
        uint32_t primary;
    } rays = {width, height, 131072.0f, 2.0f * pixel_spread, context.camera_origin,
        r_rendernext_rt_reflections_debug.GetInt() == 1 || r_rendernext_rt_reflections_debug.GetInt() == 2 ? 1u : 0u};
    commands.BindPipeline(reflect_rays_pipeline_);
    commands.BindDescriptorSet(reflect_rays_set_);
    commands.SetRootConstants(&rays, sizeof(rays));
    commands.Dispatch(groups_x, groups_y, 1);
    UavBarrier(commands);
    TraceRounds(context, kResolveReflection);

    bool const has_static = static_.built_count > 0;
    gpu::DescriptorSet& shade = *reflect_shade_set_;
    shade.BindBuffer(*rays_.buffer, 15);
    shade.BindBuffer(*hit_records_, 16);
    shade.BindBuffer(*(has_static ? static_ : dynamic_).triangle_buffer.buffer, 17);
    shade.BindBuffer(*(dynamic_.built_count > 0 ? dynamic_ : static_).triangle_buffer.buffer, 18);
    shade.BindImage(*reflection_, 19);
    shade.BindImage(*raster_ids_, 20);
    struct ShadeConstants
    {
        uint32_t width, height;
        float pixel_spread;
        uint32_t debug;
        uint32_t instances, cubes, colors, faces;
    } shade_constants = {width, height, pixel_spread, static_cast<uint32_t>(r_rendernext_rt_reflections_debug.GetInt()),
        context.scene.instances.Size(), context.scene.ambient_cubes.Size(), context.scene.static_colors.Size(),
        context.scene.face_lightmaps.Size()};
    commands.BindPipeline(reflect_shade_pipeline_);
    commands.BindDescriptorSet(reflect_shade_set_);
    commands.SetRootConstants(&shade_constants, sizeof(shade_constants));
    commands.Dispatch(groups_x, groups_y, 1);
    commands.StorageBarrier(reflection_);
    TransitionRenderImage(context.backend, reflection_, gpu::ImageLayout::kShaderRead);
    context.rt_reflection = reflection_;
}

void RayTracingTask::Execute(RenderTaskContext& context)
{
    context.rt_sun_visibility = nullptr;
    context.rt_reflection = nullptr;
    uploads_.clear();
    // Last frame's command list has run (RenderNext waits for every frame).
    if (rr_stream_)
        rrReleaseExternalCommandStream(rr_context_, rr_stream_);
    rr_stream_ = nullptr;

    RenderScene const& scene = context.scene;
    bool const shadows = context.rt_sun_shadows && scene.lights.Size() != 0;
    if (!shadows && !context.rt_reflections)
        return;

    try
    {
        if (!bindings_ready_ || !scene.vertices.GpuBuffer() || !scene.indices.GpuBuffer() || !rr_context_)
            throw std::runtime_error("RadeonRays: missing scene resources");
        if (rt_radeonrays::GetCommandStream(rr_context_, *context.backend.cmd_buffer, &rr_stream_) != RR_SUCCESS)
            throw std::runtime_error("RadeonRays: rrGetCommandStreamFromD3D12CommandList failed");

        uint32_t const static_count = (std::min)(scene.static_instance_count, scene.instances.Size());
        std::vector<uint32_t> static_casters;
        for (uint32_t i = 0; i < static_count; ++i)
        {
            if (scene.InActiveWorld(i) && IsTraced(scene, scene.instances[i]))
                static_casters.push_back(i);
        }
        if (!static_collected_ || static_world_ != scene.active_world || static_casters != static_casters_)
            CollectStatic(scene, static_casters);
        // AppendTriangles adds this frame's dynamic casters to the flag.
        has_alpha_triangles_ = static_has_alpha_;
        CollectDynamic(scene, static_count);

        EnsureTargets(context);
        // The camera flags already enable RT sampling. A room with only native
        // or translucent surfaces must not expose the previous view's results.
        if (scene.active_world && static_.triangles.empty() && dynamic_.triangles.empty())
        {
            auto clear = [&](gpu::ImagePtr const& image, float value)
            {
                TransitionRenderImage(context.backend, image, gpu::ImageLayout::kRenderTarget);
                context.backend.cmd_buffer->ClearImage(image, value, value, value, value);
                TransitionRenderImage(context.backend, image, gpu::ImageLayout::kShaderRead);
                return image;
            };
            if (shadows)
                context.rt_sun_visibility = clear(visibility_, 1.f);
            if (context.rt_reflections)
                context.rt_reflection = clear(reflection_, 0.f);
            return;
        }
        BuildGeometry(context, static_, false);
        BuildGeometry(context, dynamic_, true);
        if (static_.built_count == 0 && dynamic_.built_count == 0)
            throw std::runtime_error("RadeonRays: empty acceleration structure");
        DrawPrepass(context);
        PrepareTrace(context);
        if (shadows)
            TraceShadows(context);
        if (context.rt_reflections)
            TraceReflections(context);
    }
    catch (...)
    {
        // The list may already contain RR commands. Abort the entire frame,
        // keeping resources alive until RenderView discards the command list.
        rr_failed_ = true;
        throw;
    }
}
