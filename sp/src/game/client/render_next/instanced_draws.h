#pragma once

#include "render_scene.h"

#include <algorithm>
#include <numeric>
#include <tuple>

// One DrawIndexed of the same geometry for several scene instances. The vertex shader reads the
// scene instance from the pass's id buffer at first_id + SV_InstanceID (g_draw_instance_ids, t16).
struct InstancedDraw
{
    uint32_t index_count = 0;
    uint32_t index_offset = 0;
    int32_t vertex_offset = 0;
    uint32_t first_id = 0;
    uint32_t instance_count = 0;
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
        draws_.push_back({index_count, instance.index_offset, static_cast<int32_t>(instance.vertex_offset),
            ids_.Size(), 1, variant});
        split_ = false;
        ids_.Append(instance_index);
    }

    void Add(uint32_t instance_index, RenderInstance const& instance, uint32_t variant = 0)
    {
        Add(instance_index, instance, variant, instance.index_count);
    }

    uint32_t DrawCount() const { return static_cast<uint32_t>(draws_.size()); }
    InstancedDraw const& operator[](size_t index) const { return draws_[index]; }

    // Uploads the ids. Call once per frame, before the pass records its draws.
    void Sync(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer) { ids_.Sync(device, cmd_buffer); }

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

    // Records one draw. root_constants[0] is replaced with the draw's first id.
    void Record(gpu::CommandBuffer& commands, size_t draw_index, uint32_t* root_constants, size_t constant_count) const
    {
        InstancedDraw const& draw = draws_[draw_index];
        root_constants[0] = draw.first_id;
        commands.SetRootConstants(root_constants, constant_count * sizeof(uint32_t));
        commands.DrawIndexed(draw.index_count, draw.instance_count, draw.index_offset, draw.vertex_offset, 0);
    }

private:
    MirroredBuffer<uint32_t> ids_{gpu::BufferFlags::kShaderResource};
    std::vector<InstancedDraw> draws_;
    bool split_ = false;
};
