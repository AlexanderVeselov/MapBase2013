#include "cbase.h"
#include "render_backend.h"
#include "instanced_draws.h"

#pragma push_macro("Verify")
#undef Verify
#include "d3d12_buffer.hpp"
#include "d3d12_command_buffer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_descriptor_manager.hpp"
#include "d3d12_descriptor_set.hpp"
#include "d3d12_pipeline.hpp"
#include "d3d12_image.hpp"
#pragma pop_macro("Verify")
#include "dx9_interop.h"

#include <cstring>
#include <stdexcept>

namespace
{
ConVar r_rendernext_indirect("r_rendernext_indirect", "1", FCVAR_NONE,
    "Batch adjacent RenderNext indexed draws using D3D12 ExecuteIndirect.");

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
    case gpu::ImageLayout::kCopySrc:
        return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case gpu::ImageLayout::kCopyDst:
        return D3D12_RESOURCE_STATE_COPY_DEST;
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

    // CameraFrameData in render_next.cpp, rounded up to the 256-byte constant buffer granularity.
    constexpr size_t camera_size = 512;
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

void ClearDepthRegions(RenderBackendContext& context, gpu::ImagePtr const& image,
    std::vector<gpu::Rect> const& regions)
{
    // GpuApi's ClearDepthImage ignores the scissor and clears the whole DSV.
    // D3D12 also treats an empty rectangle list as a full clear.
    if (regions.empty())
        return;
    std::vector<D3D12_RECT> rects;
    rects.reserve(regions.size());
    for (auto const& r : regions)
        rects.push_back({r.x, r.y, r.x + r.width, r.y + r.height});
    auto* list = static_cast<gpu::D3D12CommandBuffer&>(*context.cmd_buffer).GetCommandList();
    auto& depth = static_cast<gpu::D3D12Image&>(*image);
    list->ClearDepthStencilView(depth.GetDSVHandle(), D3D12_CLEAR_FLAG_DEPTH, 1.f, 0,
        UINT(rects.size()), rects.data());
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

namespace
{
void TransitionBuffer(RenderBackendContext& context, gpu::BufferPtr const& buffer, D3D12_RESOURCE_STATES state)
{
    EnsureRenderCommandBuffer(context);
    auto& d3d12_buffer = static_cast<gpu::D3D12Buffer&>(*buffer);
    D3D12_RESOURCE_STATES const before = d3d12_buffer.GetCurrentState();
    if (before == state)
        return;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = d3d12_buffer.GetResource();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = state;
    static_cast<gpu::D3D12CommandBuffer&>(*context.cmd_buffer).GetCommandList()->ResourceBarrier(1, &barrier);
    d3d12_buffer.SetCurrentState(state);
}
}

void ToUnorderedAccess(RenderBackendContext& context, gpu::BufferPtr const& buffer)
{
    TransitionBuffer(context, buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

BufferReadback::~BufferReadback()
{
    if (resource_)
        static_cast<ID3D12Resource*>(resource_)->Release();
}

void BufferReadback::Record(RenderBackendContext& context, gpu::BufferPtr const& buffer)
{
    size_t const size = buffer->GetSize();
    if (!resource_ || size_ < size)
    {
        if (resource_)
            static_cast<ID3D12Resource*>(resource_)->Release();
        resource_ = nullptr;
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* resource = nullptr;
        if (FAILED(static_cast<gpu::D3D12Device&>(*context.device).GetD3D12Device()->CreateCommittedResource(&heap,
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource))))
            throw std::runtime_error("BufferReadback: failed to create a readback buffer");
        resource_ = resource;
        size_ = size;
    }
    TransitionBuffer(context, buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
    static_cast<gpu::D3D12CommandBuffer&>(*context.cmd_buffer).GetCommandList()->CopyBufferRegion(
        static_cast<ID3D12Resource*>(resource_), 0, static_cast<gpu::D3D12Buffer&>(*buffer).GetResource(), 0, size);
}

void const* BufferReadback::Map()
{
    if (!resource_)
        return nullptr;
    D3D12_RANGE range = {0, size_};
    void* data = nullptr;
    if (FAILED(static_cast<ID3D12Resource*>(resource_)->Map(0, &range, &data)))
        return nullptr;
    return data;
}

void BufferReadback::Unmap()
{
    D3D12_RANGE range = {0, 0};
    static_cast<ID3D12Resource*>(resource_)->Unmap(0, &range);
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

struct InstancedDrawList::Signature
{
    Signature(gpu::D3D12Device& device, gpu::D3D12GraphicsPipeline& pso)
        : root(pso.GetRootSignature())
    {
        static_assert(offsetof(InstancedDraw, first_id) == 0 && offsetof(InstancedDraw, index_count) == 4
            && offsetof(InstancedDraw, instance_count) == 8 && offsetof(InstancedDraw, index_offset) == 12
            && offsetof(InstancedDraw, vertex_offset) == 16 && offsetof(InstancedDraw, first_instance) == 20
            && offsetof(InstancedDraw, variant) == 4 + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
        D3D12_INDIRECT_ARGUMENT_DESC args[2] = {};
        args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        args[0].Constant = {pso.GetLayout().FindRootConstants().root_parameter_index, 0, 1};
        args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        D3D12_COMMAND_SIGNATURE_DESC desc = {sizeof(InstancedDraw), 2, args, 0};
        HRESULT hr = device.GetD3D12Device()->CreateCommandSignature(&desc, root.Get(),
            IID_PPV_ARGS(&command));
        if (FAILED(hr))
            Warning("RenderNext: CreateCommandSignature failed (0x%08lx), using direct draws.\n", hr);
    }

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12CommandSignature> command;
};

void InstancedDrawList::Sync(gpu::DevicePtr const& device, gpu::CommandBuffer& commands)
{
    ids_.Sync(device, commands);
    indirect_ = !draws_.empty() && r_rendernext_indirect.GetBool();
    if (!indirect_)
        return;

    // RN waits for the submitted frame before reusing this pass's upload heap.
    // GENERIC_READ includes INDIRECT_ARGUMENT, so no copy or barrier is needed.
    uint64_t const bytes = draws_.size() * sizeof(InstancedDraw);
    if (!arguments_ || arguments_->GetSize() < bytes)
    {
        uint64_t const capacity = ((draws_.size() + 255) / 256) * 256 * sizeof(InstancedDraw);
        arguments_ = device->CreateBuffer(capacity, sizeof(InstancedDraw), gpu::BufferFlags::kCpuAccess);
    }
    std::memcpy(arguments_->Map(), draws_.data(), size_t(bytes));
    arguments_->Unmap();
}

void InstancedDrawList::RecordRange(RenderBackendContext& backend, gpu::GraphicsPipelinePtr const& pipeline,
    gpu::DescriptorSetPtr const& descriptors, uint32_t first, uint32_t end)
{
    if (first == end)
        return;

    auto& commands = *backend.cmd_buffer;
    if (indirect_)
    {
        auto& device = static_cast<gpu::D3D12Device&>(*backend.device);
        auto& pso = static_cast<gpu::D3D12GraphicsPipeline&>(*pipeline);
        // One command signature per root signature: a pass may record the same draws with
        // pipelines of different layouts (depth prepass), and reloads can replace a root signature.
        std::shared_ptr<Signature> signature;
        for (auto const& known : signatures_)
            if (known->root.Get() == pso.GetRootSignature())
                signature = known;
        if (!signature)
        {
            signature = std::make_shared<Signature>(device, pso);
            signatures_.push_back(signature);
        }

        if (signature->command)
        {
            // GpuApi normally applies the pending graphics descriptor set inside DrawIndexed.
            auto* list = static_cast<gpu::D3D12CommandBuffer&>(commands).GetCommandList();
            auto& manager = device.GetDescriptorManager();
            ID3D12DescriptorHeap* heaps[] = {manager.GetGPUCBVSRVUAVHeap(), manager.GetGPUSamplerHeap()};
            list->SetDescriptorHeaps(2, heaps);
            for (auto const& binding : static_cast<gpu::D3D12DescriptorSet&>(*descriptors).GetBoundDescriptors())
                list->SetGraphicsRootDescriptorTable(binding.root_parameter_index,
                    manager.GetGPU(binding.gpu_descriptors.front()));

            auto* buffer = static_cast<gpu::D3D12Buffer&>(*arguments_).GetResource();
            list->ExecuteIndirect(signature->command.Get(), end - first, buffer, first * sizeof(InstancedDraw), nullptr, 0);
            return;
        }
    }

    for (uint32_t i = first; i < end; ++i)
    {
        auto const& draw = draws_[i];
        commands.SetRootConstants(&draw.first_id, sizeof(draw.first_id));
        commands.DrawIndexed(draw.index_count, draw.instance_count, draw.index_offset, draw.vertex_offset, draw.first_instance);
    }
}
