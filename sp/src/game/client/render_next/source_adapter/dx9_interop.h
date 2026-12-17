#pragma once

#include "../core/output_target.h"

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

// Source's DX9 back buffer as RenderNext's output.
class Dx9OutputTarget final : public OutputTarget
{
public:
    gpu::DevicePtr CreateDevice(gpu::Api& api) override { return CreateD3D12DeviceForD3D9Adapter(api); }
    bool PrepareFrame(gpu::Device& device, gpu::ImagePtr& color, gpu::ImagePtr& depth,
        gpu::ImagePtr* background) override
    {
        return PrepareDX9Frame(device, color, depth, background);
    }
    void CompositeFrame(bool preserve_background, bool replay_debug) override
    {
        CompositeDX9Frame(preserve_background, replay_debug);
    }
    void Release() override { ReleaseDX9Interop(); }
};
