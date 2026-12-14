#include "cbase.h"
#include "rt_sun_shadows_task.h"

#include "rt_radeonrays_interop.h"
#include "../render_backend.h"
#include "gpu_device.hpp"

#include <algorithm>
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
static ConVar r_dynamic_shadows_rt_alpha_layers("r_dynamic_shadows_rt_alpha_layers", "4", FCVAR_ARCHIVE,
    "r_dynamic_shadows 2: transparent alpha-tested texels a ray may pass before it counts as shadowed.",
    true, 1.0f, true, 16.0f);

namespace
{
constexpr uint32_t kMaxMaterialTextures = SourceTextureManager::kTextureLimit;
// RtTriangle material markers, as in rt_sun_common.hlsli.
constexpr uint32_t kNoMaterial = 0xFFFFFFFFu;
constexpr uint32_t kSkyMaterial = 0xFFFFFFFEu;
constexpr uint32_t kRrRaySize = 32;
constexpr uint32_t kRrHitSize = 16;

// The same casters as the cascaded shadow maps (RenderShadowmapsTask).
bool CastsSunShadow(RenderScene const& scene, RenderInstance const& instance)
{
    if (instance.index_count < 3 || instance.material_index >= scene.materials.Size())
        return false;
    if (instance.is_visible != RenderInstance::kVisible && instance.is_visible != RenderInstance::kShadowOnly)
        return false;
    return scene.materials[instance.material_index].blend == Material::kOpaque;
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

RtSunShadowsTask::~RtSunShadowsTask()
{
    DestroyRadeonRays();
}

void RtSunShadowsTask::Initialize(gpu::DevicePtr const& device)
{
    device_ = device.get();

    gpu::GraphicsPipelineDesc prepass_desc;
    prepass_desc.vs_filename = "render_scene.vs";
    prepass_desc.ps_filename = "rt_prepass.ps";
    prepass_desc.cull_mode = gpu::CullMode::kBack;
    prepass_desc.color_attachment_formats = {gpu::ImageFormat::kRGBA32_Float, gpu::ImageFormat::kRGBA16_Float};
    prepass_desc.depth_enabled = true;
    prepass_desc.depth_write_enabled = true;
    prepass_desc.depth_attachment_format = gpu::ImageFormat::kR32_Typeless;
    prepass_pipeline_ = device->CreateGraphicsPipeline(prepass_desc);
    prepass_desc.cull_mode = gpu::CullMode::kNone;
    prepass_nocull_pipeline_ = device->CreateGraphicsPipeline(prepass_desc);
    prepass_set_ = prepass_pipeline_->CreateDescriptorSet();

    rays_pipeline_ = device->CreateComputePipeline("rt_sun_rays.cs");
    rays_set_ = rays_pipeline_->CreateDescriptorSet();
    resolve_pipeline_ = device->CreateComputePipeline("rt_sun_resolve.cs");
    resolve_set_ = resolve_pipeline_->CreateDescriptorSet();
    finalize_pipeline_ = device->CreateComputePipeline("rt_sun_finalize.cs");
    finalize_set_ = finalize_pipeline_->CreateDescriptorSet();

    gpu::SamplerDesc sampler_desc;
    sampler_desc.min_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.mag_filter = gpu::SamplerFilter::kLinear;
    sampler_desc.address_u = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.address_v = gpu::SamplerAddressMode::kRepeat;
    sampler_desc.max_anisotropy = 8;
    texture_sampler_ = device->GetSampler(sampler_desc);
}

void RtSunShadowsTask::UpdateSceneBindings(gpu::BufferPtr const& camera_buffer, RenderScene const& scene,
    SourceTextureManager const& texture_manager)
{
    if (!prepass_set_ || !scene.instances.GpuBuffer() || !scene.vertices.GpuBuffer())
        return;

    std::vector<gpu::ImageDescriptor> textures(kMaxMaterialTextures);
    texture_manager.BuildDescriptorArray(kMaxMaterialTextures, textures);

    // The prepass runs the opaque pass's shaders, so it takes the same bindings (draw_scene_task.cpp).
    gpu::DescriptorSet& prepass = *prepass_set_;
    prepass.Clear();
    TryBind([&] { prepass.BindBuffer(*camera_buffer, 0); });
    TryBind([&] { prepass.BindBuffer(*scene.transforms.GpuBuffer(), 1); });
    TryBind([&] { prepass.BindBuffer(*scene.instances.GpuBuffer(), 2); });
    TryBind([&] { prepass.BindBuffer(*scene.static_colors.GpuBuffer(), 3); });
    TryBind([&] { prepass.BindBuffer(*scene.bones.GpuBuffer(), 4); });
    TryBind([&] { prepass.BindBuffer(*scene.ambient_cubes.GpuBuffer(), 5); });
    TryBind([&] { prepass.BindBuffer(*(scene.prev_transforms ? scene.prev_transforms : scene.transforms.GpuBuffer()), 6); });
    TryBind([&] { prepass.BindBuffer(*scene.lights.GpuBuffer(), 7); });
    TryBind([&] { prepass.BindBuffer(*scene.materials.GpuBuffer(), 8); });
    TryBind([&] { prepass.BindImageArray(textures, 0, 1); });
    TryBind([&] { prepass.BindSampler(*texture_sampler_, 0, 2); });

    gpu::DescriptorSet& resolve = *resolve_set_;
    resolve.Clear();
    resolve.BindBuffer(*scene.vertices.GpuBuffer(), 7);
    resolve.BindBuffer(*scene.indices.GpuBuffer(), 8);
    resolve.BindBuffer(*scene.materials.GpuBuffer(), 9);
    resolve.BindImageArray(textures, 0, 1);
    resolve.BindSampler(*texture_sampler_, 0, 2);
    bindings_ready_ = true;
}

bool RtSunShadowsTask::EnsureContext()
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
        Warning("RenderNext RT shadows: RadeonRays context creation failed (%d).\n", static_cast<int>(error));
        return false;
    }
    DevMsg("RenderNext RT shadows: RadeonRays DX12 context created.\n");
    return true;
}

void RtSunShadowsTask::ReleaseBuffer(RrBuffer& buffer)
{
    if (buffer.ptr && rr_context_)
        rrReleaseDevicePtr(rr_context_, buffer.ptr);
    buffer.ptr = nullptr;
    buffer.buffer.reset();
}

void RtSunShadowsTask::DestroyRadeonRays()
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

void RtSunShadowsTask::EnsureBuffer(RrBuffer& buffer, size_t size, uint32_t stride)
{
    size = AlignUp((std::max)(size, size_t(stride)), stride);
    if (buffer.buffer && buffer.buffer->GetSize() >= size)
        return;
    ReleaseBuffer(buffer);
    buffer.buffer = device_->CreateBuffer(size, stride, gpu::BufferFlags::kShaderResource | gpu::BufferFlags::kStorage);
    if (rt_radeonrays::GetDevicePtr(rr_context_, *buffer.buffer, &buffer.ptr) != RR_SUCCESS)
        throw std::runtime_error("RadeonRays: rrGetDevicePtrFromD3D12Resource failed");
}

void RtSunShadowsTask::Reset()
{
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

char const* RtSunShadowsTask::GetName() const
{
    return "RtSunShadows";
}

void RtSunShadowsTask::EnsureTargets(RenderTaskContext& context)
{
    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    size_t const pixels = size_t(width) * height;
    EnsureBuffer(rays_, pixels * kRrRaySize, kRrRaySize);
    EnsureBuffer(static_hits_, pixels * kRrHitSize, kRrHitSize);
    EnsureBuffer(dynamic_hits_, pixels * kRrHitSize, kRrHitSize);
    size_t trace_scratch = 0;
    rrGetTraceMemoryRequirements(rr_context_, static_cast<uint32_t>(pixels), &trace_scratch);
    EnsureBuffer(trace_scratch_, trace_scratch, 4);
    if (!ray_state_ || ray_state_->GetSize() < pixels * 4)
    {
        gpu::BufferFlags const flags = gpu::BufferFlags::kShaderResource | gpu::BufferFlags::kStorage;
        ray_state_ = device_->CreateBuffer(pixels * 4, 4, flags);
        lit_count_ = device_->CreateBuffer(pixels * 4, 4, flags);
    }

    if (visibility_ && visibility_->GetWidth() == width && visibility_->GetHeight() == height)
        return;
    for (gpu::ImagePtr const* image : {&positions_, &normals_, &depth_, &visibility_})
        context.backend.image_layouts.erase(image->get());
    positions_ = device_->CreateImage(width, height, gpu::ImageFormat::kRGBA32_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kShaderResource);
    normals_ = device_->CreateImage(width, height, gpu::ImageFormat::kRGBA16_Float,
        gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kShaderResource);
    depth_ = device_->CreateImage(width, height, gpu::ImageFormat::kR32_Typeless,
        gpu::ImageFlags::kDepthStencil | gpu::ImageFlags::kShaderResource);
    visibility_ = device_->CreateImage(width, height, gpu::ImageFormat::kR16_Float,
        gpu::ImageFlags::kStorage | gpu::ImageFlags::kShaderResource);
}

// World space triangles of an instance: through its transform, or positions when skinned.
void RtSunShadowsTask::AppendTriangles(RenderScene const& scene, RenderInstance const& instance,
    std::vector<Vector> const* positions, std::vector<Triangle>& out)
{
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
        Triangle triangle;
        for (int axis = 0; axis < 3; ++axis)
        {
            triangle.v0[axis] = p[0][axis];
            triangle.v1[axis] = p[1][axis];
            triangle.v2[axis] = p[2][axis];
        }
        triangle.material_index = alpha ? instance.material_index : kNoMaterial;
        triangle.vertex_offset = instance.vertex_offset;
        triangle.first_index = instance.index_offset + i;
        out.push_back(triangle);
    }
}

void RtSunShadowsTask::CollectStatic(RenderScene const& scene, std::vector<uint32_t> const& casters)
{
    static_casters_ = casters;
    static_collected_ = true;
    has_alpha_triangles_ = false;
    static_.triangles.clear();
    static_.built_count = 0;
    for (uint32_t index : casters)
        AppendTriangles(scene, scene.instances[index], nullptr, static_.triangles);
    size_t const caster_triangles = static_.triangles.size();

    // A ray that reaches a sky face first sees the sun.
    std::vector<Vector> const& sky = scene.sky_triangles;
    for (size_t i = 0; i + 2 < sky.size(); i += 3)
    {
        Triangle triangle = {};
        for (int axis = 0; axis < 3; ++axis)
        {
            triangle.v0[axis] = sky[i][axis];
            triangle.v1[axis] = sky[i + 1][axis];
            triangle.v2[axis] = sky[i + 2][axis];
        }
        triangle.material_index = kSkyMaterial;
        static_.triangles.push_back(triangle);
    }
    static_has_alpha_ = has_alpha_triangles_;
    DevMsg("RenderNext RT shadows: static geometry with %u caster and %u sky triangles.\n",
        static_cast<unsigned>(caster_triangles), static_cast<unsigned>(static_.triangles.size() - caster_triangles));
}

void RtSunShadowsTask::CollectDynamic(RenderScene const& scene, uint32_t static_count)
{
    dynamic_.triangles.clear();
    dynamic_.built_count = 0;
    std::vector<Vector> skinned;
    for (uint32_t i = static_count; i < scene.instances.Size(); ++i)
    {
        RenderInstance const& instance = scene.instances[i];
        if (!CastsSunShadow(scene, instance))
            continue;
        if (!IsSkinned(instance))
        {
            AppendTriangles(scene, instance, nullptr, dynamic_.triangles);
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
        AppendTriangles(scene, instance, &skinned, dynamic_.triangles);
    }
}

void RtSunShadowsTask::BuildGeometry(RenderTaskContext& context, Geometry& geometry, bool fast)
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

void RtSunShadowsTask::DrawPrepass(RenderTaskContext& context)
{
    RenderScene const& scene = context.scene;
    auto& commands = *context.backend.cmd_buffer;
    TransitionRenderImage(context.backend, positions_, gpu::ImageLayout::kRenderTarget);
    TransitionRenderImage(context.backend, normals_, gpu::ImageLayout::kRenderTarget);
    TransitionRenderImage(context.backend, depth_, gpu::ImageLayout::kRenderTarget);
    commands.SetRenderTargets({positions_, normals_}, depth_);
    commands.ClearImage(positions_, 0.0f, 0.0f, 0.0f, 0.0f);
    commands.ClearImage(normals_, 0.0f, 0.0f, 1.0f, 0.0f);
    commands.ClearDepthImage(depth_, 1.0f);

    commands.BindPipeline(prepass_pipeline_);
    commands.BindDescriptorSet(prepass_set_);
    commands.SetVertexBuffer(scene.vertices.GpuBuffer(), sizeof(Vertex));
    commands.SetIndexBuffer(scene.indices.GpuBuffer());
    bool nocull_bound = false;
    // DrawSceneTask's opaque selection.
    for (uint32_t index = 0; index < scene.instances.Size(); ++index)
    {
        RenderInstance const& instance = scene.instances[index];
        if (instance.index_count == 0 || instance.is_visible == RenderInstance::kHidden
            || instance.is_visible == RenderInstance::kShadowOnly || instance.is_visible == RenderInstance::kDecal)
            continue;
        Material const& material = scene.materials[instance.material_index];
        if (material.blend != Material::kOpaque || instance.color[3] < 1.0f)
            continue;
        bool const nocull = (material.flags & Material::kNoCull) != 0;
        if (nocull != nocull_bound)
        {
            commands.BindPipeline(nocull ? prepass_nocull_pipeline_ : prepass_pipeline_);
            commands.BindDescriptorSet(prepass_set_);
            nocull_bound = nocull;
        }
        commands.SetRootConstants(&index, sizeof(index));
        commands.DrawIndexed(instance.index_count, 1, instance.index_offset, static_cast<int32_t>(instance.vertex_offset),
            index);
    }
}

void RtSunShadowsTask::Trace(RenderTaskContext& context)
{
    RenderScene const& scene = context.scene;
    auto& commands = *context.backend.cmd_buffer;
    gpu::CommandBuffer& list = *context.backend.cmd_buffer;
    uint32_t const width = context.viewport_width;
    uint32_t const height = context.viewport_height;
    uint32_t const pixels = width * height;
    uint32_t const groups_x = (width + 7) / 8;
    uint32_t const groups_y = (height + 7) / 8;
    bool const has_static = static_.built_count > 0;
    bool const has_dynamic = dynamic_.built_count > 0;

    TransitionRenderImage(context.backend, positions_, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, normals_, gpu::ImageLayout::kShaderRead);
    TransitionRenderImage(context.backend, visibility_, gpu::ImageLayout::kShaderReadWrite);
    for (gpu::BufferPtr const* buffer : {&rays_.buffer, &static_hits_.buffer, &dynamic_hits_.buffer, &trace_scratch_.buffer,
             &ray_state_, &lit_count_})
        ToUnorderedAccess(list, *buffer);
    for (Geometry const* geometry : {&static_, &dynamic_})
    {
        if (geometry->built_count > 0)
            ToUnorderedAccess(list, geometry->triangle_buffer.buffer);
    }

    rays_set_->BindImage(*positions_, 0);
    rays_set_->BindImage(*normals_, 1);
    rays_set_->BindBuffer(*rays_.buffer, 2);
    rays_set_->BindBuffer(*ray_state_, 3);
    rays_set_->BindBuffer(*lit_count_, 4);

    // Slots of a missing geometry get the other one's buffers; the shader does not read them.
    Geometry const& static_or_dynamic = has_static ? static_ : dynamic_;
    Geometry const& dynamic_or_static = has_dynamic ? dynamic_ : static_;
    resolve_set_->BindBuffer(*rays_.buffer, 0);
    resolve_set_->BindBuffer(*ray_state_, 1);
    resolve_set_->BindBuffer(*lit_count_, 2);
    resolve_set_->BindBuffer(*static_hits_.buffer, 3);
    resolve_set_->BindBuffer(*dynamic_hits_.buffer, 4);
    resolve_set_->BindBuffer(*static_or_dynamic.triangle_buffer.buffer, 5);
    resolve_set_->BindBuffer(*dynamic_or_static.triangle_buffer.buffer, 6);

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

    struct ResolveConstants
    {
        uint32_t width, height;
        uint32_t alpha_test;
        uint32_t has_static;
        uint32_t has_dynamic;
    } resolve = {width, height, r_dynamic_shadows_rt_alphatest.GetBool() ? 1u : 0u, has_static ? 1u : 0u,
        has_dynamic ? 1u : 0u};
    uint32_t const rounds = (resolve.alpha_test && has_alpha_triangles_)
        ? static_cast<uint32_t>(r_dynamic_shadows_rt_alpha_layers.GetInt()) : 1u;

    for (rays.ray_index = 0; rays.ray_index < rays.ray_count; ++rays.ray_index)
    {
        commands.BindPipeline(rays_pipeline_);
        commands.BindDescriptorSet(rays_set_);
        commands.SetRootConstants(&rays, sizeof(rays));
        commands.Dispatch(groups_x, groups_y, 1);
        UavBarrier(list);

        for (uint32_t round = 0; round < rounds; ++round)
        {
            if (has_static
                && rrCmdIntersect(rr_context_, static_.bvh.ptr, RR_INTERSECT_QUERY_CLOSEST, rays_.ptr, pixels, nullptr,
                       RR_INTERSECT_QUERY_OUTPUT_FULL_HIT, static_hits_.ptr, trace_scratch_.ptr, rr_stream_) != RR_SUCCESS)
                throw std::runtime_error("RadeonRays: rrCmdIntersect failed");
            if (has_dynamic
                && rrCmdIntersect(rr_context_, dynamic_.bvh.ptr, RR_INTERSECT_QUERY_CLOSEST, rays_.ptr, pixels, nullptr,
                       RR_INTERSECT_QUERY_OUTPUT_FULL_HIT, dynamic_hits_.ptr, trace_scratch_.ptr, rr_stream_) != RR_SUCCESS)
                throw std::runtime_error("RadeonRays: rrCmdIntersect failed");
            UavBarrier(list);

            // RadeonRays changed the pipeline and root signature; GpuApi's descriptor heaps stay bound.
            commands.BindPipeline(resolve_pipeline_);
            commands.BindDescriptorSet(resolve_set_);
            commands.SetRootConstants(&resolve, sizeof(resolve));
            commands.Dispatch(groups_x, groups_y, 1);
            UavBarrier(list);
        }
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
}

void RtSunShadowsTask::Execute(RenderTaskContext& context)
{
    context.rt_sun_visibility = nullptr;
    uploads_.clear();
    // Last frame's command list has run (RenderNext waits for every frame).
    if (rr_stream_)
        rrReleaseExternalCommandStream(rr_context_, rr_stream_);
    rr_stream_ = nullptr;

    RenderScene const& scene = context.scene;
    if (!context.rt_sun_shadows || !bindings_ready_ || scene.lights.Size() == 0 || !scene.vertices.GpuBuffer()
        || !scene.indices.GpuBuffer() || !EnsureContext())
        return;

    try
    {
        if (rt_radeonrays::GetCommandStream(rr_context_, *context.backend.cmd_buffer, &rr_stream_) != RR_SUCCESS)
            throw std::runtime_error("RadeonRays: rrGetCommandStreamFromD3D12CommandList failed");

        uint32_t const static_count = (std::min)(scene.static_instance_count, scene.instances.Size());
        std::vector<uint32_t> static_casters;
        for (uint32_t i = 0; i < static_count; ++i)
        {
            if (CastsSunShadow(scene, scene.instances[i]))
                static_casters.push_back(i);
        }
        if (!static_collected_ || static_casters != static_casters_)
            CollectStatic(scene, static_casters);
        // AppendTriangles adds this frame's dynamic casters to the flag.
        has_alpha_triangles_ = static_has_alpha_;
        CollectDynamic(scene, static_count);

        EnsureTargets(context);
        BuildGeometry(context, static_, false);
        BuildGeometry(context, dynamic_, true);
        if (static_.built_count == 0 && dynamic_.built_count == 0)
            return;
        DrawPrepass(context);
        Trace(context);
        context.rt_sun_visibility = visibility_;
    }
    catch (std::exception const& e)
    {
        // Leave the opaque pass on its fallback and stop retrying.
        Warning("RenderNext RT shadows disabled: %s\n", e.what());
        DestroyRadeonRays();
        rr_failed_ = true;
    }
}
