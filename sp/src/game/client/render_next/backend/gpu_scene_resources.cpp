#include "cbase.h"
#include "gpu_scene_resources.h"
#include "../core/render_scene.h"
#include "../core/log.h"
#include "../source_adapter/materials/source_texture_manager.h"
#include "rt_lightmaps.h"
#include "render_backend.h"

#include "mathlib/compressed_vector.h"
#include "bspfile.h"
#include <algorithm>
#include <cmath>
#include <cstring>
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

// Static lights never move. Project conservative blocks of each depth cube
// into a world-space grid once, so the pixel loop has no fixed light limit.
// Lists contain IDs, not radiance. PCF and attenuation are evaluated at p.
static bool BuildLightGrid(LightmapAtlas& atlas, float cell)
{
    auto& data = atlas.static_depths;
    Vector origin = atlas.world_min - Vector(1,1,1);
    Vector extent = atlas.world_max - origin + Vector(1,1,1);
    int dims[3];
    auto cells = [&]() {
        for (int i = 0; i < 3; ++i)
            dims[i] = (std::max)(1, int(ceilf(extent[i] / cell)));
        return size_t(dims[0])*dims[1]*dims[2];
    };
    while (cells() > 131072) cell *= 2;
    std::vector<std::vector<uint32_t>> lists(cells());
    size_t entries = 0;
    for (auto& light : atlas.local_sources)
    {
        auto record = data.data() + rtlight::depthStride * light.id;
        int edge = int(record[1]);
        if (!edge) continue;
        auto depths = data.data() + record[0];
        // Beyond the runtime radius vrad_rt baked this light into BounceSky.
        float fade[3];
        std::memcpy(fade, record + 2, sizeof(fade));
        float runtime = rtlight::RuntimeRadius(light.type, (std::max)({light.intensity.x, light.intensity.y,
            light.intensity.z}), light.attenuation.x, light.attenuation.y, light.attenuation.z, fade[0], fade[1],
            fade[2]) * 1.01f + 1.f;
        Vector center = light.origin - origin;
        if (light.type == emit_surface) center += light.direction * .03125f;
        int block = edge / 8;
        float reach = 0;
        for (int face = 0; face < 6; ++face)
        {
            int z = face / 2, x = (z+1)%3, y = (z+2)%3;
            float sign = (face & 1) ? -1.f : 1.f;
            for (int v = 0; v < edge; v += block)
            for (int u = 0; u < edge; u += block)
            {
                // Expand by a texel for the four bilinear comparisons.
                float u0 = 2.f*(u-1)/edge-1, u1 = 2.f*(u+block+1)/edge-1;
                float v0 = 2.f*(v-1)/edge-1, v1 = 2.f*(v+block+1)/edge-1;
                if (light.type != emit_point)
                {
                    Vector const& n = light.direction;
                    float cone = sign*n[z] + (std::max)(u0*n[x],u1*n[x]) + (std::max)(v0*n[y],v1*n[y]);
                    if (cone <= (light.type == emit_surface ? 0.f : light.outer)) continue;
                }
                uint16_t peak = 0;
                for (int j = v; j < v+block; ++j)
                for (int i = u; i < u+block; ++i)
                {
                    int k = (face*edge+j)*edge+i;
                    peak = (std::max)(peak, uint16_t(depths[k/2] >> ((k&1)*16)));
                }
                float16 d;
                std::memcpy(&d, &peak, sizeof(peak));
                float end = (std::min)(runtime, d.GetFloat()*1.02f + 2.f);
                reach = (std::max)(reach, end);
                float limit = sign > 0 ? extent[z]-center[z] : center[z];
                end = (std::min)(end, limit);
                for (float a = 0; a < end; a += cell)
                {
                    float b = (std::min)(a+cell, end);
                    Vector lo, hi;
                    lo[z] = sign > 0 ? a : -b;
                    hi[z] = sign > 0 ? b : -a;
                    lo[x] = (std::min)(a*u0,b*u0);
                    hi[x] = (std::max)(a*u1,b*u1);
                    lo[y] = (std::min)(a*v0,b*v0);
                    hi[y] = (std::max)(a*v1,b*v1);
                    int first[3], last[3];
                    for (int i = 0; i < 3; ++i)
                    {
                        first[i] = (std::max)(0,int(floorf((lo[i]+center[i])/cell)));
                        last[i] = (std::min)(dims[i]-1,int(floorf((hi[i]+center[i])/cell)));
                    }
                    for (int k = first[2]; k <= last[2]; ++k)
                    for (int j = first[1]; j <= last[1]; ++j)
                    for (int i = first[0]; i <= last[0]; ++i)
                    {
                        auto& ids = lists[(k*dims[1]+j)*dims[0]+i];
                        if (ids.empty() || ids.back() != light.id)
                        {
                            ids.push_back(light.id);
                            // Keep address-space use bounded in the 32-bit client.
                            if (++entries > 4u*1024*1024) return false;
                        }
                    }
                }
            }
        }
        light.radius = (std::max)(2.f, (std::min)(runtime, reach*1.733f));
    }
    // Record zero is only used for hashes on disk. Reuse it for grid lookup.
    uint32_t base = uint32_t(data.size());
    data[0] = base;
    data.resize(base + 7 + lists.size()+1);
    std::memcpy(&data[base], &origin, 12);
    std::memcpy(&data[base+3], &cell, 4);
    for (int i = 0; i < 3; ++i) data[base+4+i] = dims[i];
    data.reserve(data.size()+entries);
    for (size_t i = 0; i < lists.size(); ++i)
    {
        data[base+7+i] = uint32_t(data.size());
        data.insert(data.end(), lists[i].begin(), lists[i].end());
    }
    data[base+7+lists.size()] = uint32_t(data.size());
    rn::Log(rn::LogLevel::kInfo, "RenderNext light grid: %u cells, %u references, %.1f MiB including depth.\n",
        unsigned(lists.size()), unsigned(entries), data.size()/262144.f);
    return true;
}

void UploadLightmapLayerNow(gpu::DevicePtr const& device, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    RenderScene& scene, int layer, std::vector<uint16_t>& pixels)
{
    auto& atlas = scene.lightmap_atlas;
    if (layer == 0)
    {
        // A layer the map does not have must not keep the previous map's texture.
        for (gpu::ImagePtr* old : {&scene.lightmap_texture, &scene.no_sun_texture, &scene.bounce_texture})
        {
            if (*old && *old != scene.fallback_lightmap_texture)
                image_layouts.erase(old->get());
            old->reset();
        }
    }
    gpu::ImagePtr& texture = layer == 0 ? scene.lightmap_texture : layer == 1 ? scene.no_sun_texture : scene.bounce_texture;
    gpu::Queue& queue = device->GetQueue(gpu::QueueType::kGraphics);
    gpu::CommandBufferPtr commands = queue.CreateCommandBuffer();
    texture = CreateTextureImage(device, *commands, image_layouts, atlas.width, atlas.height,
        gpu::ImageFormat::kRGBA16_Float, pixels.data(), pixels.size()*sizeof(uint16_t));
    queue.Submit(std::move(commands));
    queue.WaitIdle();
    std::vector<uint16_t>().swap(pixels);
    atlas.layers_uploaded = true;
}

void UploadLightmapPair(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene)
{
    auto& atlas = scene.lightmap_atlas;
    auto upload = [&](gpu::ImagePtr& texture, std::vector<uint16_t> const& pixels)
    {
        if (atlas.layers_uploaded)
            return;
        if (texture && texture != scene.fallback_lightmap_texture)
            image_layouts.erase(texture.get());
        texture.reset();
        if (!pixels.empty())
            texture = CreateTextureImage(device, cmd_buffer, image_layouts, atlas.width, atlas.height,
                gpu::ImageFormat::kRGBA16_Float, pixels.data(), pixels.size()*sizeof(uint16_t));
    };
    upload(scene.lightmap_texture, atlas.pixels);
    upload(scene.no_sun_texture, atlas.no_sun_pixels);
    upload(scene.bounce_texture, atlas.bounce_pixels);
    auto& grid = atlas.static_depths;
    scene.has_light_grid = !grid.empty() && scene.bounce_texture && !atlas.local_sources.empty()
        && grid[2] == atlas.world_light_count && atlas.world_light_count <= 8192;
    if (scene.has_light_grid)
    {
        // Retry with larger cells on particularly dense maps. No light is
        // discarded to meet the reference budget.
        float cell = 128;
        while (!BuildLightGrid(atlas, cell)) cell *= 2;
    }
    else grid.assign(1, 0);
    size_t bytes = grid.size() * sizeof(uint32_t);
    scene.light_grid = device->CreateBuffer(bytes, sizeof(uint32_t), gpu::BufferFlags::kShaderResource);
    UploadBufferData(device, cmd_buffer, scene.grid_staging, scene.light_grid, grid.data(), bytes);
    std::vector<uint32_t>().swap(grid);
    std::vector<uint16_t>().swap(atlas.bounce_pixels);
    std::vector<uint16_t>().swap(atlas.no_sun_pixels);
    std::vector<uint16_t>().swap(atlas.pixels);
    atlas.layers_uploaded = false;
}

void SyncRenderSceneToGpu(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene)
{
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

bool EnsureFlashlightShadowmap(gpu::DevicePtr const& device, RenderScene& scene)
{
    if (scene.flashlight_depth)
        return false;
    scene.flashlight_depth = CreateShadowmapImage(device, RenderScene::kFlashlightResolution);
    return true;
}

void ConfigureShadowmaps(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene, bool enabled, bool local)
{
    scene.local_static_depth = {};
    if (local && !scene.local_atlas)
    {
        scene.local_atlas = CreateShadowmapImage(device, RenderScene::kLocalResolution);
        scene.local_static_atlas = CreateShadowmapImage(device, RenderScene::kLocalResolution);
    }
    if (!local && scene.local_atlas)
    {
        image_layouts.erase(scene.local_atlas.get());
        image_layouts.erase(scene.local_static_atlas.get());
        scene.local_static_atlas.reset();
        scene.local_atlas.reset();
    }
    scene.local_fades.assign(local ? scene.lightmap_atlas.world_light_count + 1 : 1, 0.f);
    scene.local_faces.assign(6 * scene.local_fades.size(), {});
    scene.local_bindings.Clear();
    for (size_t i = 0; i < scene.local_fades.size(); ++i)
        scene.local_bindings.Append(LocalShadowBinding{Vector(0,0,0), 0});
    if (local)
        for (auto const& light : scene.lightmap_atlas.local_sources)
            scene.local_bindings.Data()[light.id] = {light.origin,0,light.intensity,light.type,
                light.direction,light.inner,light.attenuation,light.outer,light.exponent,light.in_ambient};
    scene.local_bindings.Sync(device, cmd_buffer);
    if (local)
        rn::Log(rn::LogLevel::kInfo, "RenderNext local shadows: %u BSP lights, %u x %u dynamic atlas, per-pixel WORLDLIGHTS.\n",
            unsigned(scene.lightmap_atlas.local_sources.size()), RenderScene::kLocalResolution, RenderScene::kLocalResolution);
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
    uint32_t shadow_matrix_count = RenderScene::kMaxShadowmaps + (local ? RenderScene::kLocalSlots : 0);
    scene.flashlight_slot = shadow_matrix_count++;
    for (uint32_t shadowmap_index = 0; shadowmap_index < shadow_matrix_count; ++shadowmap_index)
    {
        scene.shadow_matrices.Append(MakeIdentityShadowMatrix());
    }

    scene.lights.MarkDirtyRange(0, scene.lights.Size());
    scene.lights.Sync(device, cmd_buffer);
    scene.shadow_matrices.Sync(device, cmd_buffer);
}
