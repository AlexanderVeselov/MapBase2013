#pragma once

#include "gpu_command_buffer.hpp"
#include "gpu_descriptor_set.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <array>
#include "gpu_sampler.hpp"
#include <string>
#include <unordered_map>
#include <vector>

class SourceTextureManager
{
public:
    static constexpr uint32_t kTextureLimit = 2048;
    enum class Usage { kRaw, kSrgb, kCubemap, kSkyRGBS, kSkyHDR };
    void BindMaterialSamplers(gpu::DescriptorSet& descriptors) const;
    void Reset();

    uint32_t LoadTexture(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, char const* texture_name, Usage usage = Usage::kRaw, int frame = 0);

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
    std::array<gpu::SamplerPtr, 7> material_samplers_;
    gpu::ImagePtr fallback_cubemap_;
    bool reported_texture_limit_ = false;
    // Staging bytes submitted since the last queue wait. Bounds the upload heap a map load keeps mapped.
    uint64_t submitted_upload_bytes_ = 0;
};

struct SkyFaceSource
{
    std::string name;
    SourceTextureManager::Usage usage = SourceTextureManager::Usage::kSrgb;
    float transform[2][3] = {{1,0,0},{0,1,0}};
};
