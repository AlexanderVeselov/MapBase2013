#include "cbase.h"
#include "render_backend.h"

#pragma push_macro("Verify")
#undef Verify
#include "d3d12_command_buffer.hpp"
#include "d3d12_image.hpp"
#pragma pop_macro("Verify")
#include "dx9_interop.h"

#include <cstring>

namespace
{
std::string GetShaderDirectory(char const* source_file_path)
{
    std::string file_path = source_file_path;
    size_t last_separator = file_path.find_last_of("\\/");
    if (last_separator == std::string::npos)
    {
        return "shaders";
    }

    return file_path.substr(0, last_separator) + "\\shaders";
}

D3D12_RESOURCE_STATES DepthState(gpu::ImageLayout layout)
{
    switch (layout)
    {
    case gpu::ImageLayout::kRenderTarget:
        return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    case gpu::ImageLayout::kShaderRead:
        // The depth buffer is bound as an SRV in the shadow, TAA and depth export passes.
        return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    default:
        Assert(layout == gpu::ImageLayout::kUndefined);
        return D3D12_RESOURCE_STATE_COMMON;
    }
}
}

void InitializeRenderBackend(char const* source_file_path, RenderBackendContext& context,
    RenderBackendResources& resources)
{
    context.api.reset(gpu::Api::Create(gpu::ApiType::kD3D12));

    context.shader_dir = GetShaderDirectory(source_file_path);
    context.api->SetShaderPath(context.shader_dir.c_str());

    context.device = CreateD3D12DeviceForD3D9Adapter(*context.api);
    context.graphics_queue = &context.device->GetQueue(gpu::QueueType::kGraphics);

    constexpr size_t camera_size = sizeof(VMatrix) * 2 + 96;
    resources.camera_buffer = context.device->CreateBuffer(camera_size, camera_size,
        gpu::BufferFlags::kConstant);
    resources.inverse_view_proj_buffer = context.device->CreateBuffer(sizeof(VMatrix), sizeof(VMatrix),
        gpu::BufferFlags::kConstant);
}

bool ResizeRenderTargets(RenderBackendContext& context, RenderBackendResources& resources, uint32_t width, uint32_t height,
    bool hdr)
{
    if (resources.scene_color_texture && resources.scene_color_texture->GetWidth() == width
        && resources.scene_color_texture->GetHeight() == height && (resources.hdr_color_texture != nullptr) == hdr)
        return false;

    context.image_layouts.erase(resources.scene_color_texture.get());
    context.image_layouts.erase(resources.hdr_color_texture.get());
    context.image_layouts.erase(resources.velocity_texture.get());
    context.image_layouts.erase(resources.depth_texture.get());
    resources.hdr_color_texture.reset();
    if (hdr)
    {
        // Linear, pre-exposed scene color; blending is linear without sRGB views.
        resources.scene_color_texture = context.device->CreateImage(width, height, gpu::ImageFormat::kRGBA16_Float,
            gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kStorage);
        resources.hdr_color_texture = context.device->CreateImage(width, height, gpu::ImageFormat::kRGBA16_Float,
            gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kStorage);
    }
    else
    {
        resources.scene_color_texture = context.device->CreateImage(width, height, gpu::ImageFormat::kBGRA8_UNorm,
            gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kRenderTarget | gpu::ImageFlags::kStorage
                | gpu::ImageFlags::kSrgbViews);
    }
    resources.velocity_texture = context.device->CreateImage(width, height, gpu::ImageFormat::kRG16_Float,
        gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kRenderTarget);
    resources.depth_texture = context.device->CreateImage(width, height, gpu::ImageFormat::kR32_Typeless,
        gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kDepthStencil);
    return true;
}

void EnsureRenderCommandBuffer(RenderBackendContext& context)
{
    if (!context.cmd_buffer)
    {
        context.cmd_buffer = context.graphics_queue->CreateCommandBuffer();
    }
}

void TransitionRenderImage(RenderBackendContext& context, gpu::ImagePtr const& image, gpu::ImageLayout desired_layout)
{
    gpu::ImageLayout& current_layout = context.image_layouts[image.get()];
    if (current_layout == desired_layout)
    {
        return;
    }

    EnsureRenderCommandBuffer(context);
    if (gpu::HasFlag(image->GetFlags(), gpu::ImageFlags::kDepthStencil))
    {
        // GpuApi maps shader-read depth images to DEPTH_READ, which is for a read-only DSV.
        auto& command_buffer = static_cast<gpu::D3D12CommandBuffer&>(*context.cmd_buffer);
        auto& depth = static_cast<gpu::D3D12Image&>(*image);
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = depth.GetResource();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = DepthState(current_layout);
        barrier.Transition.StateAfter = DepthState(desired_layout);
        command_buffer.GetCommandList()->ResourceBarrier(1, &barrier);
    }
    else
    {
        context.cmd_buffer->TransitionBarrier(image, current_layout, desired_layout);
    }
    current_layout = desired_layout;
}

void SubmitRenderCommandsAndWait(RenderBackendContext& context)
{
    if (!context.cmd_buffer)
    {
        return;
    }

    context.graphics_queue->Submit(std::move(context.cmd_buffer));
    context.graphics_queue->WaitIdle();
}

void UploadBufferData(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer, gpu::BufferPtr& staging_buffer,
    gpu::BufferPtr const& dst_buffer, void const* data, size_t data_size)
{
    if (!dst_buffer || !data || data_size == 0)
    {
        return;
    }

    if (!staging_buffer)
    {
        staging_buffer = device->CreateBuffer(data_size, 1, gpu::BufferFlags::kCpuAccess);
    }
    else if (staging_buffer->GetSize() < data_size)
    {
        staging_buffer->Resize(data_size);
    }

    void* mapped_data = staging_buffer->Map();
    std::memcpy(mapped_data, data, data_size);
    staging_buffer->Unmap();
    cmd_buffer.CopyBuffer(staging_buffer, 0, dst_buffer, 0, data_size);
}
