#include "bake.h"
#include "gpu_api.hpp"
#include "gpu_device.hpp"
#include "gpu_pipeline.hpp"
#include "d3d12_buffer.hpp"
#include "d3d12_command_buffer.hpp"
#include "d3d12_device.hpp"
#include <chrono>
#include <cstdio>

namespace bake
{
namespace
{
using namespace gpu;

// GpuApi currently exposes image transitions but no general buffer transitions
// or READBACK heap. Keep the two backend-specific operations in this adapter.
void Transition(CommandBuffer& cmd, Buffer& buffer, D3D12_RESOURCE_STATES state)
{
    auto& resource = static_cast<D3D12Buffer&>(buffer);
    if (resource.GetCurrentState() == state)
        return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource.GetResource(), 0, resource.GetCurrentState(), state};
    static_cast<D3D12CommandBuffer&>(cmd).GetCommandList()->ResourceBarrier(1, &b);
    resource.SetCurrentState(state);
}

void SubmitAndRead(Device& device, Queue& queue, CommandBufferPtr cmd, Buffer& result, std::span<Lighting> dst)
{
    auto* native = static_cast<D3D12Device&>(device).GetD3D12Device();
    auto* src = static_cast<D3D12Buffer&>(result).GetResource();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    auto desc = src->GetDesc();
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> staging;
    Check(SUCCEEDED(native->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
              nullptr, IID_PPV_ARGS(&staging))),
        "Cannot allocate readback buffer");
    Transition(*cmd, result, D3D12_RESOURCE_STATE_COPY_SOURCE);
    static_cast<D3D12CommandBuffer&>(*cmd).GetCommandList()->CopyBufferRegion(staging.Get(), 0, src, 0,
        dst.size_bytes());
    queue.Submit(std::move(cmd));
    queue.WaitIdle();
    Check(SUCCEEDED(native->GetDeviceRemovedReason()), "GPU lost during bake");
    void* data = nullptr;
    D3D12_RANGE read{0, dst.size_bytes()}, write{0, 0};
    Check(SUCCEEDED(staging->Map(0, &read, &data)), "GPU readback failed");
    std::memcpy(dst.data(), data, dst.size_bytes());
    staging->Unmap(0, &write);
}

struct Uploads
{
    Device& device;
    CommandBuffer& cmd;
    std::vector<BufferPtr> staging;
    template <class T>
    BufferPtr Copy(std::span<T const> data, BufferFlags flags = BufferFlags::kShaderResource)
    {
        auto src = device.CreateBuffer(data.size_bytes(), sizeof(T), BufferFlags::kCpuAccess);
        std::memcpy(src->Map(), data.data(), data.size_bytes());
        src->Unmap();
        staging.push_back(src);
        auto dst = device.CreateBuffer(data.size_bytes(), sizeof(T), flags);
        cmd.CopyBuffer(src, 0, dst, 0, data.size_bytes());
        Transition(cmd, *dst, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return dst;
    }
};
}  // namespace

std::vector<Lighting> Trace(Scene const& scene, Options const& options)
{
    using namespace gpu;
    std::unique_ptr<Api> api(Api::Create(ApiType::kD3D12));
    wchar_t exe[32768];
    DWORD length = GetModuleFileNameW(nullptr, exe, std::size(exe));
    Check(length && length < std::size(exe), "Cannot resolve executable path");
    api->SetShaderPath(fs::path(exe).parent_path().string().c_str());
    auto device = api->CreateDevice();
    Check(device->SupportsRayQuery(), "DXR 1.1 Ray Query is required");
    auto pipeline = device->CreateComputePipeline("bake.hlsl");
    auto& queue = device->GetQueue(QueueType::kGraphics);
    AccelerationStructurePtr blas, tlas;
    BufferPtr surfaces, lights, materials, pixels;
    uint32_t opaqueCount = 0;
    {
        auto cmd = queue.CreateCommandBuffer();
        Uploads upload{*device, *cmd};
        // Keep the hardware opaque path for ordinary geometry. DXR numbers
        // primitives separately for each geometry in the BLAS.
        std::vector<uint32_t> indices;
        std::vector<Surface> ordered;
        for (bool opaque : {true,false})
        {
            for (uint32_t i = 0; i < scene.surfaces.size(); ++i)
            {
                auto& s = scene.surfaces[i];
                if ((scene.materials.entries.at(s.material).cutoff < 0) != opaque) continue;
                indices.insert(indices.end(), {3*i, 3*i+1, 3*i+2});
                ordered.push_back(s);
            }
            if (opaque) opaqueCount = uint32_t(ordered.size());
        }
        AccelerationStructureGeometryDesc geo{};
        geo.vertex_buffer = upload.Copy<Vec>(scene.vertices, BufferFlags::kAccelerationStructureBuildInput);
        geo.index_buffer = upload.Copy<uint32_t>(indices, BufferFlags::kAccelerationStructureBuildInput);
        geo.vertex_stride = sizeof(Vec);
        geo.vertex_count = uint32_t(indices.size());
        std::vector<AccelerationStructureGeometryDesc> geometries;
        geo.index_count = 3*opaqueCount;
        if (geo.index_count) geometries.push_back(geo);
        geo.opaque = false;
        geo.index_offset = geo.index_count*sizeof(uint32_t);
        geo.index_count = geo.vertex_count-geo.index_count;
        if (geo.index_count) geometries.push_back(geo);
        blas = device->CreateBottomLevelAccelerationStructure(geometries);
        cmd->BuildBottomLevelAccelerationStructure(*blas, geometries);
        tlas = device->CreateTopLevelAccelerationStructure(1);
        AccelerationStructureInstanceDesc instance{};
        instance.bottom_level = blas.get();
        cmd->BuildTopLevelAccelerationStructure(*tlas, {instance});
        surfaces = upload.Copy<Surface>(ordered);
        materials = upload.Copy<ShadingMaterial>(scene.materials.entries);
        pixels = upload.Copy<uint32_t>(scene.materials.pixels);
        lights = upload.Copy<Light>(scene.lights);
        queue.Submit(std::move(cmd));
        queue.WaitIdle();
    }

    std::vector<Lighting> result(scene.samples.size());
    // A fixed work budget can starve the GPU: d1_trainstation_02 used just
    // two thread groups per synchronous readback. Start conservatively, then
    // scale by measured dispatch + readback time. Keep a hard ceiling in case
    // the next region is much more expensive (e.g. moving from sky to indoors).
    using Clock = std::chrono::steady_clock;
    size_t work = options.skyRays + scene.lights.size() * (1 + options.bounces * options.rays);
    auto limit = [work](size_t budget) {
        return std::clamp<size_t>(budget / work / 64, 1, 1024) * 64;
    };
    size_t batch = limit(1u << 28);
    // At very low occupancy a single wave can already exceed the timing
    // target. Do not keep shrinking the dispatch in response to that latency.
    size_t const minBatch = limit(1u << 26);
    size_t const maxBatch = limit(1u << 30);
    auto lastReport = Clock::now();
    std::fprintf(stderr, "DXR: 0%% (0/%zu samples, %zu lights)\n", result.size(), scene.lights.size());
    for (size_t first = 0; first < result.size();)
    {
        auto start = Clock::now();
        size_t count = std::min(batch, result.size() - first);
        auto cmd = queue.CreateCommandBuffer();
        Uploads upload{*device, *cmd};
        auto samples = upload.Copy<Sample>(std::span(scene.samples).subspan(first, count));
        auto output = device->CreateBuffer(count * sizeof(Lighting), sizeof(Lighting), BufferFlags::kStorage);
        Transition(*cmd, *output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto bindings = pipeline->CreateDescriptorSet();
        bindings->BindAccelerationStructure(*tlas, 0);
        bindings->BindBuffer(*surfaces, 1);
        bindings->BindBuffer(*lights, 2);
        bindings->BindBuffer(*samples, 3);
        bindings->BindBuffer(*output, 4);
        bindings->BindBuffer(*materials, 6);
        bindings->BindBuffer(*pixels, 7);
        struct Constants
        {
            uint32_t count, lights, rays, skyRays;
            Vec skyOrigin;
            float skyScale;
            uint32_t opaqueCount;
        } constants{uint32_t(count), uint32_t(scene.lights.size()), options.bounces * options.rays,
            options.skyRays, scene.skyOrigin, scene.skyScale, opaqueCount};
        cmd->BindPipeline(pipeline);
        cmd->BindDescriptorSet(bindings);
        cmd->SetRootConstants(&constants, sizeof(constants));
        cmd->Dispatch(uint32_t((count + 63) / 64), 1, 1);
        SubmitAndRead(*device, queue, std::move(cmd), *output, std::span(result).subspan(first, count));
        first += count;
        auto now = Clock::now();
        if (now - lastReport >= std::chrono::seconds(2) || first == result.size())
        {
            std::fprintf(stderr, "DXR: %zu%% (%zu/%zu samples, batch %zu)\n",
                first * 100 / result.size(), first, result.size(), batch);
            lastReport = now;
        }
        // Grow at most twofold towards 50 ms. Leave room for contention
        // before backing off so a single slow submission does not starve DXR.
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        if (ms < 35 || ms > 250)
        {
            size_t target = ms > 250 ? batch / 2 : batch * 50 / std::max<size_t>(1, ms);
            batch = std::clamp<size_t>(target / 64 * 64, minBatch, std::min(maxBatch, batch * 2));
        }
    }
    return result;
}
}  // namespace bake
