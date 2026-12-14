#include "cbase.h"
#include "gpu_scene_resources.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <vector>

namespace
{
gpu::ImagePtr CreateTextureImage(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, uint32_t width, uint32_t height,
    gpu::ImageFormat format, void const* data, size_t data_size)
{
    gpu::ImagePtr image =
        device->CreateImage(width, height, format, gpu::ImageFlags::kShaderResource);
    gpu::ImageLayout& current_layout = image_layouts[image.get()];
    if (current_layout != gpu::ImageLayout::kCopyDst)
    {
        cmd_buffer.TransitionBarrier(image, current_layout, gpu::ImageLayout::kCopyDst);
        current_layout = gpu::ImageLayout::kCopyDst;
    }
    cmd_buffer.UploadImage(image, data, data_size);
    if (current_layout != gpu::ImageLayout::kShaderRead)
    {
        cmd_buffer.TransitionBarrier(image, current_layout, gpu::ImageLayout::kShaderRead);
        current_layout = gpu::ImageLayout::kShaderRead;
    }
    return image;
}

gpu::ImagePtr CreateShadowmapImage(gpu::DevicePtr const& device, uint32_t resolution)
{
    return device->CreateImage(resolution, resolution, gpu::ImageFormat::kR32_Typeless,
        gpu::ImageFlags::kShaderResource | gpu::ImageFlags::kDepthStencil);
}
}

void RenderScene::EnsureFallbackTextures(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts)
{
    if (!fallback_lightmap_texture)
    {
        std::array<uint8_t, 4> fallback_lightmap_pixels = {255, 255, 255, 255};
        fallback_lightmap_texture =
            CreateTextureImage(device, cmd_buffer, image_layouts, 1, 1, gpu::ImageFormat::kRGBA8_UNorm,
                fallback_lightmap_pixels.data(), fallback_lightmap_pixels.size());
    }

    if (!fallback_shadowmap_texture)
    {
        float fallback_shadow_depth = 1.0f;
        fallback_shadowmap_texture =
            CreateTextureImage(device, cmd_buffer, image_layouts, 1, 1, gpu::ImageFormat::kR32_Float,
                &fallback_shadow_depth, sizeof(fallback_shadow_depth));
    }
}

void UploadSkyboxTexturesToGpu(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, std::array<SkyFaceSource, 6> const& skybox_texture_names,
    SourceTextureManager& texture_manager, RenderScene& out_scene)
{
    out_scene.EnsureFallbackTextures(device, cmd_buffer, image_layouts);

    for (size_t i = 0; i < skybox_texture_names.size(); ++i)
    {
        auto const& source = skybox_texture_names[i];
        auto& face = out_scene.sky_faces[i];
        face.texture = texture_manager.LoadTexture(device, cmd_buffer, image_layouts,
            source.name.c_str(), source.usage) & 0xffffu;
        std::copy_n(source.transform[0], 3, face.u);
        std::copy_n(source.transform[1], 3, face.v);
    }
}

void UploadLightmapPair(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene)
{
    auto& atlas = scene.lightmap_atlas;
    auto upload = [&](gpu::ImagePtr& texture, std::vector<uint16_t> const& pixels)
    {
        if (texture && texture != scene.fallback_lightmap_texture)
            image_layouts.erase(texture.get());
        texture.reset();
        if (!pixels.empty())
            texture = CreateTextureImage(device, cmd_buffer, image_layouts, atlas.width, atlas.height,
                gpu::ImageFormat::kRGBA16_Float, pixels.data(), pixels.size()*sizeof(uint16_t));
    };
    upload(scene.lightmap_texture, atlas.pixels);
    upload(scene.no_sun_texture, atlas.no_sun_pixels);
    std::vector<uint16_t>().swap(atlas.no_sun_pixels);
}

void SyncRenderSceneToGpu(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager)
{
    (void)texture_manager;
    (void)material_manager;

    scene.EnsureFallbackTextures(device, cmd_buffer, image_layouts);

    UploadLightmapPair(device, cmd_buffer, image_layouts, scene);

    if (scene.materials.Empty())
    {
        scene.materials.Append(Material{});
    }

    scene.transforms.Sync(device, cmd_buffer);
    scene.prev_transforms.Sync(device, cmd_buffer);
    scene.bones.Sync(device, cmd_buffer);
    scene.prev_bones.Sync(device, cmd_buffer);
    scene.instances.Sync(device, cmd_buffer);
    scene.static_colors.Sync(device, cmd_buffer);
    scene.ambient_cubes.Sync(device, cmd_buffer);
    scene.materials.Sync(device, cmd_buffer);
    scene.face_lightmaps.Sync(device, cmd_buffer);
    scene.vertices.Sync(device, cmd_buffer);
    scene.indices.Sync(device, cmd_buffer);
}

void ConfigureShadowmaps(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene, bool enabled)
{
    uint32_t assigned_shadowmap_count = 0;
    SceneLight* lights = scene.lights.Data();
    for (uint32_t light_index = 0; light_index < scene.lights.Size(); ++light_index)
    {
        SceneLight& light = lights[light_index];
        light.shadowmap_index = SceneLight::kInvalidShadowmapIndex;
        if (!enabled || light_index != 0)
        {
            continue;
        }

        light.shadowmap_index = 0;
        assigned_shadowmap_count = RenderScene::kMaxShadowmaps;
    }

    for (size_t i = assigned_shadowmap_count; i < scene.shadowmap_textures.size(); ++i)
    {
        image_layouts.erase(scene.shadowmap_textures[i].get());
    }
    scene.shadowmap_textures.resize(assigned_shadowmap_count);
    for (uint32_t shadowmap_index = 0; shadowmap_index < assigned_shadowmap_count; ++shadowmap_index)
    {
        if (!scene.shadowmap_textures[shadowmap_index])
        {
            scene.shadowmap_textures[shadowmap_index] = CreateShadowmapImage(device, RenderScene::kShadowmapResolution);
        }
    }

    scene.shadow_matrices.Reset();
    uint32_t shadow_matrix_count = assigned_shadowmap_count > 0 ? assigned_shadowmap_count : 1;
    for (uint32_t shadowmap_index = 0; shadowmap_index < shadow_matrix_count; ++shadowmap_index)
    {
        scene.shadow_matrices.Append(MakeIdentityShadowMatrix());
    }

    scene.lights.MarkDirtyRange(0, scene.lights.Size());
    scene.lights.Sync(device, cmd_buffer);
    scene.shadow_matrices.Sync(device, cmd_buffer);
}
