#pragma once

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "mathlib/vector.h"

#include <cstdint>
#include <array>
#include <unordered_map>
#include <vector>

struct RenderScene;
struct LocalSource;

// Uploads one packed atlas layer (0 Full, 1 NoSun, 2 BounceSky) and waits for the copy, then
// releases the CPU pixels. UploadLightmapPair keeps the textures uploaded this way.
void UploadLightmapLayerNow(gpu::DevicePtr const& device, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    RenderScene& scene, int layer, std::vector<uint16_t>& pixels);

void UploadLightmapPair(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene);

void SyncRenderSceneToGpu(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene);

void ConfigureShadowmaps(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene, bool enabled, bool local);
// The flashlight's shadow map, created on first use. True if it was created.
bool EnsureFlashlightShadowmap(gpu::DevicePtr const& device, RenderScene& scene);

// The light editor: replaces the grid cells of one light with those its new depth cube (edge x edge
// texels per face, as LightmapAtlas::static_depths stores them, rendered at origin and aimed along
// direction) reaches, and updates its runtime and grid radii. False, with the light unchanged, if
// the grid has no room. UploadLightGrid then copies the lists to the GPU.
bool UpdateLightGridCells(RenderScene& scene, LocalSource& light, uint32_t const* depths, uint32_t edge,
    Vector const& origin, Vector const& direction);
void UploadLightGrid(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer, RenderScene& scene);
