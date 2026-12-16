#include "rt_radeonrays_interop.h"

#include "d3d12_buffer.hpp"
#include "d3d12_command_buffer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_queue.hpp"

#include <radeonrays_dx.h>

namespace rt_radeonrays
{
RRError CreateContext(gpu::Device& device, RRContext* out_context)
{
    gpu::D3D12Device& d3d12_device = static_cast<gpu::D3D12Device&>(device);
    ID3D12CommandQueue* queue =
        static_cast<gpu::D3D12Queue&>(d3d12_device.GetQueue(gpu::QueueType::kGraphics)).GetQueue();
    return rrCreateContextDX(RR_API_VERSION, d3d12_device.GetD3D12Device(), queue, out_context);
}

RRError GetDevicePtr(RRContext context, gpu::Buffer& buffer, RRDevicePtr* out_ptr)
{
    return rrGetDevicePtrFromD3D12Resource(context, static_cast<gpu::D3D12Buffer&>(buffer).GetResource(), 0, out_ptr);
}

RRError GetCommandStream(RRContext context, gpu::CommandBuffer& cmd_buffer, RRCommandStream* out_stream)
{
    return rrGetCommandStreamFromD3D12CommandList(context,
        static_cast<gpu::D3D12CommandBuffer&>(cmd_buffer).GetCommandList(), out_stream);
}

void ToUnorderedAccess(gpu::CommandBuffer& cmd_buffer, gpu::Buffer& buffer)
{
    gpu::D3D12Buffer& d3d12_buffer = static_cast<gpu::D3D12Buffer&>(buffer);
    D3D12_RESOURCE_STATES const state = d3d12_buffer.GetCurrentState();
    if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        return;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = d3d12_buffer.GetResource();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    static_cast<gpu::D3D12CommandBuffer&>(cmd_buffer).GetCommandList()->ResourceBarrier(1, &barrier);
    d3d12_buffer.SetCurrentState(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void UavBarrier(gpu::CommandBuffer& cmd_buffer)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    static_cast<gpu::D3D12CommandBuffer&>(cmd_buffer).GetCommandList()->ResourceBarrier(1, &barrier);
}
}
