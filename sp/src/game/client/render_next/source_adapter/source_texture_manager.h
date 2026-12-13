#pragma once

#include "gpu_command_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class SourceTextureManager
{
public:
    static constexpr uint32_t kTextureLimit = 2048;
    enum class Usage { kRaw, kSrgb, kCubemap };
    void Reset();

    uint32_t LoadTexture(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, char const* texture_name, Usage usage = Usage::kRaw);

    uint32_t GetTextureCount() const;
    gpu::ImagePtr const& GetTexture(uint32_t texture_id) const;
    // Cube maps live in the same id space as 2D textures but need TextureCube views: the 2D array
    // gets the fallback texture in cube slots and the cube array the fallback cube in 2D slots.
    void BuildDescriptorArray(uint32_t count, std::vector<gpu::ImageDescriptor>& out_descriptors,
        bool cubemaps = false) const;

private:
    void EnsureFallbackTexture(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts);

private:
    std::unordered_map<std::string, uint32_t> texture_ids_by_name_;
    std::vector<gpu::ImagePtr> textures_;
    gpu::ImagePtr fallback_cubemap_;
    bool reported_texture_limit_ = false;
};
