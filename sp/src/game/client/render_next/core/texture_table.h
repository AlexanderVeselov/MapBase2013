#pragma once

#include "gpu_descriptor_set.hpp"

#include <cstdint>
#include <vector>

// The material textures the scene's texture ids index. The host loads them; tasks only bind them.
class TextureTable
{
public:
    // Descriptor array size: texture ids are below this limit.
    static constexpr uint32_t kTextureLimit = 2048;

    virtual ~TextureTable() = default;
    virtual uint32_t GetTextureCount() const = 0;
    // Cube maps live in the same id space as 2D textures but need TextureCube views: the 2D array
    // gets the fallback texture in cube slots and the cube array the fallback cube in 2D slots.
    virtual void BuildDescriptorArray(uint32_t count, std::vector<gpu::ImageDescriptor>& out_descriptors,
        bool cubemaps = false) const = 0;
    // The material samplers at s3..s9 of space 2, indexed by the sampling bits of a texture id.
    virtual void BindMaterialSamplers(gpu::DescriptorSet& descriptors) const = 0;
};
