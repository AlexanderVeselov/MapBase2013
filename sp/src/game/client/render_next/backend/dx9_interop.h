#pragma once

#include "gpu_types.hpp"

namespace gpu
{
class Api;
class Device;
}

gpu::DevicePtr CreateD3D12DeviceForD3D9Adapter(gpu::Api& api);
// background: if not null, receives a copy of Source's render target as it is now (the native 3D
// skybox), ready for DX12 to read.
bool PrepareDX9Frame(gpu::Device& device, gpu::ImagePtr& color, gpu::ImagePtr& depth, gpu::ImagePtr* background = nullptr);
void CompositeDX9Frame(bool preserve_background, bool replay_debug = false);
void ReleaseDX9Interop();
