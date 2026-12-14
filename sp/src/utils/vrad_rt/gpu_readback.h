#pragma once
#include "bake.h"
#include "gpu_api.hpp"
#include "gpu_device.hpp"
#include "gpu_pipeline.hpp"
#include "d3d12_buffer.hpp"
#include "d3d12_command_buffer.hpp"
#include "d3d12_device.hpp"

namespace bake::readback
{
using namespace gpu;

// GpuApi currently exposes image transitions but no general buffer transitions
// or READBACK heap. Keep the two backend-specific operations in this adapter.
inline void Transition(CommandBuffer& cmd, Buffer& buffer, D3D12_RESOURCE_STATES state)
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

template<typename T>
void SubmitAndRead(Device& device, Queue& queue, CommandBufferPtr cmd, Buffer& result, std::span<T> dst)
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
    Check(SUCCEEDED(native->GetDeviceRemovedReason()), "GPU lost during readback");
    void* data = nullptr;
    D3D12_RANGE read{0, dst.size_bytes()}, write{0, 0};
    Check(SUCCEEDED(staging->Map(0, &read, &data)), "GPU readback failed");
    std::memcpy(dst.data(), data, dst.size_bytes());
    staging->Unmap(0, &write);
}

}  // namespace bake::readback
