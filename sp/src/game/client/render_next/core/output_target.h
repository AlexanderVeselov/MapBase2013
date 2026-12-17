#pragma once

#include "gpu_types.hpp"

namespace gpu
{
class Api;
class Device;
}

// The host's window surface: RenderNext renders into the host's color and depth targets and hands
// the frame back for presentation.
class OutputTarget
{
public:
    virtual ~OutputTarget() = default;
    // The DX12 device on the adapter the host presents from.
    virtual gpu::DevicePtr CreateDevice(gpu::Api& api) = 0;
    // Shares the host's current color and depth targets with the device. background: if not null,
    // receives a copy of the host's color target as it is now, ready for the device to read.
    virtual bool PrepareFrame(gpu::Device& device, gpu::ImagePtr& color, gpu::ImagePtr& depth,
        gpu::ImagePtr* background) = 0;
    // Hands the rendered frame back to the host. preserve_background: keep the host's pixels where
    // RenderNext drew nothing. replay_debug: composite the last frame again, over what the host drew since.
    virtual void CompositeFrame(bool preserve_background, bool replay_debug) = 0;
    // Releases the shared targets, for example when the host resets its device.
    virtual void Release() = 0;
};
