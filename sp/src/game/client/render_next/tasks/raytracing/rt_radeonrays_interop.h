#pragma once

#include "gpu_buffer.hpp"
#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"

#include <radeonrays.h>

// GpuApi's D3D12 objects for RadeonRays. Kept apart from the Source headers, whose macros break the
// Windows SDK headers.
namespace rt_radeonrays
{
RRError CreateContext(gpu::Device& device, RRContext* out_context);
RRError GetDevicePtr(RRContext context, gpu::Buffer& buffer, RRDevicePtr* out_ptr);
RRError GetCommandStream(RRContext context, gpu::CommandBuffer& cmd_buffer, RRCommandStream* out_stream);
// RadeonRays binds every buffer as a root UAV, so buffers it touches are kept in UNORDERED_ACCESS.
void ToUnorderedAccess(gpu::CommandBuffer& cmd_buffer, gpu::Buffer& buffer);
void UavBarrier(gpu::CommandBuffer& cmd_buffer);
}
