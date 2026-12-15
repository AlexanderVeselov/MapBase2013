#pragma once

#include "render_scene.h"
#include "source_adapter/source_material_manager.h"
#include "source_adapter/source_texture_manager.h"

#include "gpu_buffer.hpp"
#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <cstdint>
#include <array>
#include <unordered_map>

void UploadSkyboxTexturesToGpu(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, std::array<SkyFaceSource, 6> const& skybox_texture_names,
    SourceTextureManager& texture_manager, RenderScene& out_scene);

void UploadLightmapPair(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene);

void SyncRenderSceneToGpu(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager);

void ConfigureShadowmaps(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene, bool enabled, bool local);
// The flashlight's shadow map, created on first use. True if it was created.
bool EnsureFlashlightShadowmap(gpu::DevicePtr const& device, RenderScene& scene);

