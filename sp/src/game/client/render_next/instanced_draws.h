#pragma once

#include "render_backend.h"

#include <algorithm>
#include <numeric>
#include <tuple>

// One DrawIndexed of the same geometry for several scene instances. The vertex shader reads the
// scene instance from the pass's id buffer at first_id + SV_InstanceID (g_draw_instance_ids, t16).
struct InstancedDraw
{
    // ExecuteIndirect reads one root constant followed by D3D12_DRAW_INDEXED_ARGUMENTS.
    uint32_t first_id;
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t index_offset;
    int32_t vertex_offset;
    uint32_t first_instance;
    uint32_t variant = 0;  // the pass's pipeline for this draw
};

// Static instances [0, static_instance_count) sorted so that instances which share geometry and
// material are adjacent. Built again whenever the static instances change.
inline std::vector<uint32_t> const& StaticInstanceOrder(RenderScene& scene)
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

// Calls f(instance_index) for the instances [first, end), static ones in StaticInstanceOrder.
template <class F>
void ForEachInstanceGrouped(RenderScene& scene, uint32_t first, uint32_t end, F&& f)
{
    uint32_t const static_end = (std::min)(end, scene.static_instance_count);
    if (first < static_end)
    {
        for (uint32_t index : StaticInstanceOrder(scene))
        {
            if (index >= first && index < static_end)
                f(index);
        }
    }
    for (uint32_t index = (std::max)(first, scene.static_instance_count); index < end; ++index)
        f(index);
}

class InstancedDrawList
{
public:
    void Clear()
    {
        ids_.Clear();
        draws_.clear();
        split_ = false;
    }

    // The next Add starts a new draw, as for another render target.
    void Split() { split_ = true; }

    // Adds an instance to the last draw when it continues it with the same geometry and variant.
    void Add(uint32_t instance_index, RenderInstance const& instance, uint32_t variant, uint32_t index_count)
    {
        if (!draws_.empty() && !split_)
        {
            InstancedDraw& last = draws_.back();
            if (last.index_offset == instance.index_offset && last.index_count == index_count
                && last.vertex_offset == static_cast<int32_t>(instance.vertex_offset) && last.variant == variant
                && last.first_id + last.instance_count == ids_.Size())
            {
                ids_.Append(instance_index);
                ++last.instance_count;
                return;
            }
        }
        draws_.push_back({ids_.Size(), index_count, 1, instance.index_offset,
            static_cast<int32_t>(instance.vertex_offset), 0, variant});
        split_ = false;
        ids_.Append(instance_index);
    }

    void Add(uint32_t instance_index, RenderInstance const& instance, uint32_t variant = 0)
    {
        Add(instance_index, instance, variant, instance.index_count);
    }

    uint32_t DrawCount() const { return static_cast<uint32_t>(draws_.size()); }
    InstancedDraw const& operator[](size_t index) const { return draws_[index]; }

    // Preserve pass order, including sorted translucency. Never group across targets.
    uint32_t VariantEnd(uint32_t first) const
    {
        uint32_t end = first + 1;
        while (end < DrawCount() && draws_[end].variant == draws_[first].variant)
            ++end;
        return end;
    }

    // Upload once per pass before recording any of its ranges.
    void Sync(gpu::DevicePtr const& device, gpu::CommandBuffer& commands);

    gpu::BufferPtr const& Buffer() const { return ids_.GpuBuffer(); }

    // Binds the id buffer to t16 when it changed since the last bind (nullptr after a Clear of the set).
    void Bind(gpu::DescriptorSet& set, gpu::Buffer const*& bound) const
    {
        if (Buffer() && Buffer().get() != bound)
        {
            set.BindBuffer(*Buffer(), 16);
            bound = Buffer().get();
        }
    }

    // The caller has bound the pipeline, descriptor set and any per-target constants.
    void RecordRange(RenderBackendContext& backend, gpu::GraphicsPipelinePtr const& pipeline,
        gpu::DescriptorSetPtr const& descriptors, uint32_t first, uint32_t end);

private:
    struct Signature;
    std::vector<std::shared_ptr<Signature>> signatures_;
    gpu::BufferPtr arguments_;
    bool indirect_ = false;
    MirroredBuffer<uint32_t> ids_{gpu::BufferFlags::kShaderResource, 1024};
    std::vector<InstancedDraw> draws_;
    bool split_ = false;
};
