#pragma once

#include "gpu_api.hpp"
#include "gpu_buffer.hpp"
#include "gpu_command_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "gpu_pipeline.hpp"
#include "gpu_queue.hpp"
#include "gpu_sampler.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct RenderBackendContext
{
    std::unique_ptr<gpu::Api> api;
    gpu::DevicePtr device;
    gpu::Queue* graphics_queue = nullptr;
    gpu::CommandBufferPtr cmd_buffer;
    std::unordered_map<gpu::Image*, gpu::ImageLayout> image_layouts;
    std::string shader_dir;
};

struct RenderBackendResources
{
    gpu::ImagePtr color_texture;
    gpu::ImagePtr scene_color_texture;
    // r_rendernext_hdr: the temporally resolved linear HDR color, read by the post-processing pass.
    gpu::ImagePtr hdr_color_texture;
    gpu::ImagePtr velocity_texture;
    gpu::ImagePtr depth_texture;
    gpu::ImagePtr shared_depth_texture;
    // r_rendernext_hdr with the native 3D skybox: Source's render target before the composite.
    gpu::ImagePtr background_texture;
    gpu::BufferPtr camera_buffer;
    gpu::BufferPtr camera_staging_buffer;
    gpu::BufferPtr inverse_view_proj_buffer;
    gpu::BufferPtr inverse_view_proj_staging_buffer;
};

class OutputTarget;

// Creates the device through output, on the adapter the host presents from.
void InitializeRenderBackend(char const* source_file_path, OutputTarget& output, RenderBackendContext& context,
    RenderBackendResources& resources);
bool ResizeRenderTargets(RenderBackendContext& context, RenderBackendResources& resources, uint32_t width, uint32_t height,
    bool hdr);
void EnsureRenderCommandBuffer(RenderBackendContext& context);
void TransitionRenderImage(RenderBackendContext& context, gpu::ImagePtr const& image, gpu::ImageLayout desired_layout);
void ClearDepthRegions(RenderBackendContext& context, gpu::ImagePtr const& image,
    std::vector<gpu::Rect> const& regions);
void SubmitRenderCommandsAndWait(RenderBackendContext& context);
// Before a shader writes a buffer: GpuApi does not track buffers bound to descriptor sets.
void ToUnorderedAccess(RenderBackendContext& context, gpu::BufferPtr const& buffer);

// Copies a GPU buffer into CPU-readable memory. GpuApi has no readback heap.
class BufferReadback
{
public:
    BufferReadback() = default;
    BufferReadback(BufferReadback const&) = delete;
    BufferReadback& operator=(BufferReadback const&) = delete;
    ~BufferReadback();

    void Record(RenderBackendContext& context, gpu::BufferPtr const& buffer);
    // The copy is complete once the recorded commands have finished.
    void const* Map();
    void Unmap();

private:
    void* resource_ = nullptr; // ID3D12Resource on a readback heap
    size_t size_ = 0;
};

void UploadBufferData(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer, gpu::BufferPtr& staging_buffer,
    gpu::BufferPtr const& dst_buffer, void const* data, size_t data_size);
