#include "cbase.h"
#include "instanced_draws.h"

#pragma push_macro("Verify")
#undef Verify
#include "d3d12_buffer.hpp"
#include "d3d12_command_buffer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_descriptor_manager.hpp"
#include "d3d12_descriptor_set.hpp"
#include "d3d12_pipeline.hpp"
#pragma pop_macro("Verify")

#include <numeric>
#include <tuple>

namespace
{
ConVar r_rendernext_indirect("r_rendernext_indirect", "1", FCVAR_NONE,
    "Batch adjacent RenderNext indexed draws using D3D12 ExecuteIndirect.");
}

std::vector<uint32_t> const& StaticInstanceOrder(RenderScene& scene)
{
    if (scene.static_order_count == scene.static_instance_count
        && scene.static_order.size() == scene.static_instance_count)
        return scene.static_order;

    scene.static_order.resize(scene.static_instance_count);
    std::iota(scene.static_order.begin(), scene.static_order.end(), 0u);
    auto key = [&](uint32_t i)
    {
        RenderInstance const& instance = scene.instances[i];
        return std::make_tuple(instance.vertex_offset, instance.index_offset, instance.index_count, instance.material_index);
    };
    std::stable_sort(scene.static_order.begin(), scene.static_order.end(),
        [&](uint32_t a, uint32_t b) { return key(a) < key(b); });
    scene.static_order_count = scene.static_instance_count;
    return scene.static_order;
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
