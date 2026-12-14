#pragma once

#include "gpu_types.hpp"

namespace gpu
{
class Api;
class Device;
}

gpu::DevicePtr CreateD3D12DeviceForD3D9Adapter(gpu::Api& api);
bool PrepareDX9Frame(gpu::Device& device, gpu::ImagePtr& color, gpu::ImagePtr& depth);
void CompositeDX9Frame(bool preserve_background, bool replay_debug = false);
void ReleaseDX9Interop();
