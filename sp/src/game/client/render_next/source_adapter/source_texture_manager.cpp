#include "cbase.h"
#include "source_texture_manager.h"
#include "gpu_queue.hpp"

#include "filesystem.h"
#include "mathlib/compressed_vector.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "tier2/tier2.h"
#include "tier1/utlbuffer.h"
#include "vtf/vtf.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace
{
struct LoadedTextureData
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t layer_count = 1;
    uint32_t sampling = 0;
    bool linear_hdr = false;
    // Layer-major: mip_pixels[layer * mip_count + mip].
    std::vector<std::vector<uint8_t>> mip_pixels;
};

std::array<uint8_t, 16> MakeFallbackTexturePixels()
{
    return {255, 0, 255, 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 0, 255, 255};
}

std::string StripExtension(std::string path)
{
    size_t extension_pos = path.find_last_of('.');
    if (extension_pos != std::string::npos && !Q_stricmp(path.c_str() + extension_pos, ".vtf"))
    {
        path.erase(extension_pos);
    }
    return path;
}

void TransitionImage(gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    gpu::ImagePtr const& image, gpu::ImageLayout desired_layout)
{
    if (!image)
    {
        Warning("render_next: attempted to transition a null texture image\n");
        return;
    }

    gpu::ImageLayout& current_layout = image_layouts[image.get()];
    if (current_layout == desired_layout)
    {
        return;
    }

    cmd_buffer.TransitionBarrier(image, current_layout, desired_layout);
    current_layout = desired_layout;
}

gpu::ImagePtr CreateTextureImage(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, uint32_t width, uint32_t height,
    gpu::ImageFormat format, std::vector<std::vector<uint8_t>> const& mip_pixels, uint32_t layer_count = 1)
{
    if (!device)
    {
        Warning("render_next: cannot create texture image without a GPU device\n");
        return {};
    }

    if (width == 0 || height == 0)
    {
        Warning("render_next: cannot create texture image with invalid size %ux%u\n", width, height);
        return {};
    }

    if (mip_pixels.empty() || mip_pixels[0].empty())
    {
        Warning("render_next: cannot create texture image %ux%u without pixel data\n", width, height);
        return {};
    }

    bool const cubemap = layer_count == 6;
    if (layer_count == 0 || mip_pixels.size() % layer_count != 0)
    {
        Warning("render_next: texture %ux%u has %u subresources for %u layers\n", width, height, unsigned(mip_pixels.size()),
            layer_count);
        return {};
    }

    uint32_t mip_count = static_cast<uint32_t>(mip_pixels.size()) / layer_count;
    gpu::ImageFlags flags = gpu::ImageFlags::kShaderResource;
    if (cubemap)
        flags |= gpu::ImageFlags::kCubemap;
    gpu::ImagePtr image = device->CreateImage(width, height, format, flags, mip_count, layer_count);
    if (!image)
    {
        Warning("render_next: CreateImage failed for texture %ux%u\n", width, height);
        return {};
    }

    TransitionImage(cmd_buffer, image_layouts, image, gpu::ImageLayout::kCopyDst);
    for (uint32_t layer = 0; layer < layer_count; ++layer)
    {
        for (uint32_t mip_level = 0; mip_level < mip_count; ++mip_level)
        {
            std::vector<uint8_t> const& mip_data = mip_pixels[layer * mip_count + mip_level];
            if (mip_data.empty())
            {
                Warning("render_next: texture mip %u for %ux%u is empty\n", mip_level, width, height);
                return {};
            }

            cmd_buffer.UploadImage(image, mip_data.data(), mip_data.size(), mip_level, layer);
        }
    }

    TransitionImage(cmd_buffer, image_layouts, image, gpu::ImageLayout::kShaderRead);
    return image;
}

void DecodeBc4Block(uint8_t const* block, uint8_t (&pixels)[16])
{
    uint8_t values[8] = {block[0], block[1]};
    if (values[0] > values[1])
    {
        for (int i = 1; i <= 6; ++i)
            values[i + 1] = static_cast<uint8_t>(((7 - i) * values[0] + i * values[1]) / 7);
    }
    else
    {
        for (int i = 1; i <= 4; ++i)
            values[i + 1] = static_cast<uint8_t>(((5 - i) * values[0] + i * values[1]) / 5);
        values[6] = 0;
        values[7] = 255;
    }

    uint64_t selectors = 0;
    for (unsigned i = 0; i < 6; ++i)
        selectors |= uint64_t(block[i + 2]) << (8 * i);
    for (unsigned i = 0; i < 16; ++i)
        pixels[i] = values[(selectors >> (3 * i)) & 7];
}

// BC1 color block as the GPU decodes it. ImageLoader's DXT path expands 565 colors with plain
// shifts (r << 3, g << 2), which darkens every texel slightly and shifts the hue towards green;
// Source draws DXT textures through the hardware decoder, which replicates the high bits.
void DecodeBc1ColorBlock(uint8_t const* block, bool allow_transparent, uint8_t (&pixels)[16][4])
{
    uint16_t const c0 = uint16_t(block[0] | (block[1] << 8));
    uint16_t const c1 = uint16_t(block[2] | (block[3] << 8));
    auto expand = [](uint16_t c, uint8_t (&out)[4])
    {
        uint32_t const r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
        out[0] = uint8_t((r << 3) | (r >> 2));
        out[1] = uint8_t((g << 2) | (g >> 4));
        out[2] = uint8_t((b << 3) | (b >> 2));
        out[3] = 255;
    };
    uint8_t palette[4][4];
    expand(c0, palette[0]);
    expand(c1, palette[1]);
    for (int i = 0; i < 3; ++i)
    {
        if (c0 > c1 || !allow_transparent)
        {
            palette[2][i] = uint8_t((2 * palette[0][i] + palette[1][i] + 1) / 3);
            palette[3][i] = uint8_t((palette[0][i] + 2 * palette[1][i] + 1) / 3);
        }
        else
        {
            palette[2][i] = uint8_t((palette[0][i] + palette[1][i] + 1) / 2);
            palette[3][i] = 0;
        }
    }
    palette[2][3] = 255;
    palette[3][3] = (c0 > c1 || !allow_transparent) ? 255 : 0;

    uint32_t const selectors = uint32_t(block[4]) | (uint32_t(block[5]) << 8) | (uint32_t(block[6]) << 16)
        | (uint32_t(block[7]) << 24);
    for (unsigned i = 0; i < 16; ++i)
        std::memcpy(pixels[i], palette[(selectors >> (2 * i)) & 3], 4);
}

bool DecodeDxtTexture(uint8_t const* input, ::ImageFormat format, uint8_t* output, int width, int height)
{
    bool const dxt1 = format == IMAGE_FORMAT_DXT1 || format == IMAGE_FORMAT_DXT1_ONEBITALPHA;
    for (int by = 0; by < height; by += 4)
    {
        for (int bx = 0; bx < width; bx += 4)
        {
            uint8_t pixels[16][4];
            uint8_t alpha[16];
            bool has_alpha = false;
            if (format == IMAGE_FORMAT_DXT3)
            {
                for (int i = 0; i < 16; ++i)
                    alpha[i] = uint8_t(((input[i / 2] >> (4 * (i & 1))) & 15) * 17);
                has_alpha = true;
                input += 8;
            }
            else if (format == IMAGE_FORMAT_DXT5)
            {
                DecodeBc4Block(input, alpha);
                has_alpha = true;
                input += 8;
            }
            // Only DXT1 has the 3-color mode; DXT3/5 always use 4 colors.
            DecodeBc1ColorBlock(input, dxt1, pixels);
            input += 8;

            for (int y = 0; y < 4 && by + y < height; ++y)
            {
                for (int x = 0; x < 4 && bx + x < width; ++x)
                {
                    int const i = y * 4 + x;
                    uint8_t* pixel = output + ((by + y) * width + bx + x) * 4;
                    std::memcpy(pixel, pixels[i], 4);
                    if (has_alpha)
                        pixel[3] = alpha[i];
                }
            }
        }
    }
    return true;
}

bool ConvertTexturePixels(uint8_t const* input, ::ImageFormat format, uint8_t* output, int width, int height)
{
    if (format == IMAGE_FORMAT_DXT1 || format == IMAGE_FORMAT_DXT1_ONEBITALPHA || format == IMAGE_FORMAT_DXT3
        || format == IMAGE_FORMAT_DXT5)
        return DecodeDxtTexture(input, format, output, width, height);
    if (format != IMAGE_FORMAT_ATI2N && format != IMAGE_FORMAT_ATI1N)
        return ImageLoader::ConvertImageFormat(input, format, output, IMAGE_FORMAT_RGBA8888, width, height, 0, 0);

    bool normal_map = format == IMAGE_FORMAT_ATI2N;
    for (int by = 0; by < height; by += 4)
    {
        for (int bx = 0; bx < width; bx += 4)
        {
            uint8_t red[16], green[16] = {};
            DecodeBc4Block(input, red);
            if (normal_map)
                DecodeBc4Block(input + 8, green);
            input += normal_map ? 16 : 8;

            for (int y = 0; y < 4 && by + y < height; ++y)
            {
                for (int x = 0; x < 4 && bx + x < width; ++x)
                {
                    int i = y * 4 + x;
                    uint8_t* pixel = output + ((by + y) * width + bx + x) * 4;
                    pixel[0] = red[i];
                    pixel[1] = normal_map ? green[i] : red[i];
                    pixel[2] = red[i];
                    if (normal_map)
                    {
                        float nx = red[i] / 127.5f - 1.0f;
                        float ny = green[i] / 127.5f - 1.0f;
                        float nz = std::sqrt((std::max)(0.0f, 1.0f - nx * nx - ny * ny));
                        pixel[2] = static_cast<uint8_t>(127.5f * (nz + 1.0f) + 0.5f);
                    }
                    pixel[3] = 255;
                }
            }
        }
    }
    return true;
}

bool LoadTextureRgba(char const* texture_name, LoadedTextureData& out_texture, bool cubemap, bool rgbs, int frame)
{
    if (!texture_name || texture_name[0] == '\0')
    {
        return false;
    }

    std::string vtf_path = "materials/" + StripExtension(texture_name) + ".vtf";
    CUtlBuffer buffer;
    if (!g_pFullFileSystem->ReadFile(vtf_path.c_str(), "GAME", buffer))
    {
        return false;
    }

    IVTFTexture* vtf_texture = CreateVTFTexture();
    if (!vtf_texture)
    {
        return false;
    }

    bool success = false;
    do
    {
        if (!vtf_texture->Unserialize(buffer))
        {
            break;
        }

        int width = vtf_texture->Width();
        int height = vtf_texture->Height();
        // Cube maps keep their six faces as array layers in VTF face order, which matches the
        // D3D cube face order (+X, -X, +Y, -Y, +Z, -Z) Source's texCUBE samples.
        if (width <= 0 || height <= 0 || (cubemap
            && (!vtf_texture->IsCubeMap() || vtf_texture->FaceCount() < 6 || width != height || width > 2048)))
        {
            break;
        }

        if (vtf_texture->FrameCount() <= 0)
            break;
        if (frame < 0 || frame >= vtf_texture->FrameCount())
            frame = 0;
        int const flags = vtf_texture->Flags();
        // High bits of 2D handles select the sampler in material_sampling.hlsli.
        out_texture.sampling = cubemap ? 0u : ((flags & TEXTUREFLAGS_CLAMPS ? 1u : 0u)
            | (flags & TEXTUREFLAGS_CLAMPT ? 2u : 0u) | (flags & TEXTUREFLAGS_POINTSAMPLE ? 4u : 0u));
        auto const format = vtf_texture->Format();
        out_texture.linear_hdr = rgbs || format == IMAGE_FORMAT_RGBA16161616F || format == IMAGE_FORMAT_RGBA16161616;
        auto const kDstFormat = out_texture.linear_hdr ? IMAGE_FORMAT_RGBA16161616F : IMAGE_FORMAT_RGBA8888;
        out_texture.width = static_cast<uint32_t>(width);
        out_texture.height = static_cast<uint32_t>(height);
        int mip_count = (flags & TEXTUREFLAGS_NOMIP) ? 1 : vtf_texture->MipCount();
        if (mip_count <= 0)
        {
            break;
        }

        int const layer_count = cubemap ? 6 : 1;
        out_texture.layer_count = static_cast<uint32_t>(layer_count);
        out_texture.mip_pixels.clear();
        out_texture.mip_pixels.resize(size_t(mip_count) * layer_count);

        for (int mip_level = 0; mip_level < mip_count && !out_texture.mip_pixels.empty(); ++mip_level)
        {
            int mip_width = 0;
            int mip_height = 0;
            int mip_depth = 0;
            vtf_texture->ComputeMipLevelDimensions(mip_level, &mip_width, &mip_height, &mip_depth);
            if (mip_width <= 0 || mip_height <= 0)
            {
                out_texture.mip_pixels.clear();
                break;
            }

            size_t image_size = static_cast<size_t>(ImageLoader::GetMemRequired(mip_width, mip_height, 1, kDstFormat, false));
            for (int face = 0; face < layer_count; ++face)
            {
                std::vector<uint8_t>& mip_pixels = out_texture.mip_pixels[size_t(face) * mip_count + mip_level];
                mip_pixels.resize(image_size);
                auto* source = vtf_texture->ImageData(frame, face, mip_level);
                if (format == IMAGE_FORMAT_RGBA16161616F)
                    std::memcpy(mip_pixels.data(), source, image_size);
                else if (out_texture.linear_hdr)
                {
                    // RGBS stores an independent multiplier per texel, so decode
                    // before filtering. Source integer HDR uses 12 fractional bits.
                    size_t const count = size_t(mip_width) * mip_height;
                    std::vector<uint8_t> rgba;
                    if (rgbs)
                    {
                        rgba.resize(count * 4);
                        if (!ConvertTexturePixels(source, format, rgba.data(), mip_width, mip_height))
                        {
                            out_texture.mip_pixels.clear();
                            break;
                        }
                    }
                    for (size_t i = 0; i < count * 4; ++i)
                    {
                        float16 value;
                        if (rgbs)
                            value.SetFloat(i % 4 == 3 ? 1.0f : rgba[i] * rgba[i | 3] * (8.0f / (255.0f * 255.0f)));
                        else
                            value.SetFloat((source[2*i] | (source[2*i+1] << 8)) / (i % 4 == 3 ? 65535.0f : 4096.0f));
                        uint16_t bits = value.GetBits();
                        std::memcpy(mip_pixels.data() + 2*i, &bits, sizeof(bits));
                    }
                }
                else if (!ConvertTexturePixels(source, format, mip_pixels.data(), mip_width, mip_height))
                {
                    out_texture.mip_pixels.clear();
                    break;
                }
            }
        }

        if (out_texture.mip_pixels.empty())
        {
            break;
        }

        success = true;
    } while (false);

    DestroyVTFTexture(vtf_texture);
    return success;
}
}

void SourceTextureManager::Reset()
{
    texture_ids_by_name_.clear();
    reported_texture_limit_ = false;
    textures_.clear();
    fallback_cubemap_.reset();
}

void SourceTextureManager::EnsureFallbackTexture(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts)
{
    if (!textures_.empty() && textures_[0])
    {
        return;
    }

    for (unsigned i = 1; i <= material_samplers_.size(); ++i)
    {
        gpu::SamplerDesc sampler;
        if (i & 1) sampler.address_u = gpu::SamplerAddressMode::kClampToEdge;
        if (i & 2) sampler.address_v = gpu::SamplerAddressMode::kClampToEdge;
        if (i & 4) sampler.min_filter = sampler.mag_filter = gpu::SamplerFilter::kNearest;
        else sampler.max_anisotropy = 8;
        material_samplers_[i - 1] = device->GetSampler(sampler);
    }

    std::array<uint8_t, 16> fallback_pixels = MakeFallbackTexturePixels();
    gpu::ImagePtr fallback_texture = CreateTextureImage(device, cmd_buffer, image_layouts, 2, 2, gpu::ImageFormat::kRGBA8_UNorm,
        {std::vector<uint8_t>(fallback_pixels.begin(), fallback_pixels.end())});
    if (!fallback_texture)
    {
        Warning("render_next: failed to create fallback texture\n");
        return;
    }

    if (textures_.empty())
    {
        textures_.push_back(std::move(fallback_texture));
    }
    else
    {
        textures_[0] = std::move(fallback_texture);
    }

    // Black cube for the cube descriptor slots that hold 2D textures.
    std::vector<std::vector<uint8_t>> black_faces(6, std::vector<uint8_t>{0, 0, 0, 255});
    fallback_cubemap_ = CreateTextureImage(device, cmd_buffer, image_layouts, 1, 1, gpu::ImageFormat::kRGBA8_UNorm,
        black_faces, 6);
    if (!fallback_cubemap_)
        Warning("render_next: failed to create fallback cube map\n");
}

void SourceTextureManager::BindMaterialSamplers(gpu::DescriptorSet& descriptors) const
{
    for (uint32_t i = 0; i < material_samplers_.size(); ++i)
        descriptors.BindSampler(*material_samplers_[i], i + 3, 2);
}

uint32_t SourceTextureManager::LoadTexture(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, char const* texture_name, Usage usage, int frame)
{
    EnsureFallbackTexture(device, cmd_buffer, image_layouts);

    if (!texture_name || texture_name[0] == '\0')
    {
        return 0;
    }

    bool cubemap = usage == Usage::kCubemap;
    bool srgb = usage == Usage::kSrgb;
    bool const hdr = cubemap && g_pMaterialSystemHardwareConfig
        && g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE;
    std::string stem = StripExtension(texture_name);
    bool const explicit_hdr = stem.size() >= 4 && !Q_stricmp(stem.c_str() + stem.size() - 4, ".hdr");
    if (cubemap && explicit_hdr)
        stem.resize(stem.size() - 4);
    std::string texture_key = std::to_string(int(usage)) + (hdr ? ":hdr:" : ":") + stem + ":" + std::to_string(frame);
    auto existing = texture_ids_by_name_.find(texture_key);
    if (existing != texture_ids_by_name_.end())
    {
        return existing->second;
    }

    if (textures_.size() >= kTextureLimit)
    {
        if (!reported_texture_limit_)
        {
            Warning("RenderNext reached its limit of %u textures on this map.\n", kTextureLimit);
            reported_texture_limit_ = true;
        }
        texture_ids_by_name_.emplace(texture_key, 0u);
        return 0;
    }

    LoadedTextureData texture_data;
    bool const loaded_hdr = hdr && LoadTextureRgba((stem + ".hdr").c_str(), texture_data, true, false, frame);
    if (!loaded_hdr && !LoadTextureRgba(stem.c_str(), texture_data, cubemap, usage == Usage::kSkyRGBS, frame))
    {
        texture_ids_by_name_.emplace(texture_key, 0u);
        return 0;
    }

    gpu::ImagePtr texture;
    try
    {
        // Record each texture's upload on its own command buffer and submit it now: it runs before the frame's
        // commands on the same queue. Kept on the frame's command buffer, a map load's staging buffers all
        // stay alive until the frame ends and exhaust the 32-bit address space on texture-heavy maps.
        gpu::Queue& queue = device->GetQueue(gpu::QueueType::kGraphics);
        gpu::CommandBufferPtr upload_cmd_buffer = queue.CreateCommandBuffer();
        texture = CreateTextureImage(device, *upload_cmd_buffer, image_layouts, texture_data.width, texture_data.height,
            // LDR envmaps are bound with sRGB reads (lightmappedgeneric_dx9_helper.cpp), so texels are
            // decoded before filtering.
            texture_data.linear_hdr ? gpu::ImageFormat::kRGBA16_Float :
                srgb || (cubemap && !loaded_hdr) ? gpu::ImageFormat::kRGBA8_SRGB : gpu::ImageFormat::kRGBA8_UNorm, texture_data.mip_pixels,
            texture_data.layer_count);
        queue.Submit(std::move(upload_cmd_buffer));
        for (std::vector<uint8_t> const& subresource : texture_data.mip_pixels)
            submitted_upload_bytes_ += subresource.size();
        uint64_t const kUploadWaitBytes = 64ull << 20;
        if (submitted_upload_bytes_ >= kUploadWaitBytes)
        {
            queue.WaitIdle();
            submitted_upload_bytes_ = 0;
        }
        if (texture && (loaded_hdr || usage == Usage::kSkyRGBS))
            DevMsg(2, "RenderNext %s '%s' uploaded as %s\n", loaded_hdr ? "HDR cubemap" : "RGBS sky",
                stem.c_str(), texture_data.linear_hdr ? "RGBA16F" : "RGBA8");
    }
    catch (std::exception const& error)
    {
        Warning("render_next: failed to create texture '%s' (%ux%u, %u bytes): %s\n",
            texture_name, texture_data.width, texture_data.height,
            unsigned(texture_data.mip_pixels.empty() ? 0 : texture_data.mip_pixels[0].size()), error.what());
        texture_ids_by_name_.emplace(texture_key, 0u);
        return 0;
    }
    catch (...)
    {
        Warning("render_next: failed to create texture '%s' (%ux%u, %u bytes): unknown exception\n",
            texture_name, texture_data.width, texture_data.height,
            unsigned(texture_data.mip_pixels.empty() ? 0 : texture_data.mip_pixels[0].size()));
        texture_ids_by_name_.emplace(texture_key, 0u);
        return 0;
    }

    if (!texture)
    {
        Warning("render_next: CreateTextureImage returned null for texture '%s' (%ux%u, %u bytes)\n",
            texture_name, texture_data.width, texture_data.height,
            unsigned(texture_data.mip_pixels.empty() ? 0 : texture_data.mip_pixels[0].size()));
        texture_ids_by_name_.emplace(texture_key, 0u);
        return 0;
    }

    uint32_t texture_id = static_cast<uint32_t>(textures_.size());
    texture_id |= texture_data.sampling << 16;
    textures_.push_back(std::move(texture));
    texture_ids_by_name_.emplace(std::move(texture_key), texture_id);
    return texture_id;
}

uint32_t SourceTextureManager::GetTextureCount() const
{
    return static_cast<uint32_t>(textures_.size());
}

gpu::ImagePtr const& SourceTextureManager::GetTexture(uint32_t texture_id) const
{
    if (textures_.empty())
    {
        static gpu::ImagePtr empty_texture;
        return empty_texture;
    }

    texture_id &= 0xffffu;
    if (texture_id >= textures_.size() || !textures_[texture_id])
    {
        return textures_[0];
    }

    return textures_[texture_id];
}

void SourceTextureManager::BuildDescriptorArray(uint32_t count, std::vector<gpu::ImageDescriptor>& out_descriptors,
    bool cubemaps) const
{
    out_descriptors.resize(count);
    for (uint32_t texture_index = 0; texture_index < count; ++texture_index)
    {
        gpu::ImagePtr const* texture = &GetTexture(texture_index);
        bool const is_cubemap = *texture && gpu::HasFlag((*texture)->GetFlags(), gpu::ImageFlags::kCubemap);
        if (is_cubemap != cubemaps)
            texture = cubemaps ? &fallback_cubemap_ : &GetTexture(0);
        gpu::ImagePtr const& image = *texture;
        gpu::ImageView full_view = {};
        if (image)
        {
            full_view.mip_count = image->GetMipCount();
        }

        out_descriptors[texture_index] = gpu::ImageDescriptor{image.get(), full_view};
    }
}
