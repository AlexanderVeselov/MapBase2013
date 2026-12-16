#pragma once

#include "bsp_types.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"

#include <unordered_map>
#include <vector>

class SourceMaterialManager;
class SourceTextureManager;
struct LightmapAtlas;
struct RenderScene;

bool RefreshLightmapAtlas(LightmapAtlas& atlas, bool has_sun_pair);
// Bake the shadow lightmap set of the loaded map again with 'rays' paths per sample, ignoring the
// cache and the autobake setting. The next RefreshLightmapAtlas bakes it and reloads the atlas.
void RequestLightmapRebake(int rays);

void LoadBsp(char const* filename, RenderScene& io_scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager, LightmapAtlas& out_lightmap_atlas,
    std::vector<BrushModelSourceRange>& out_brush_model_ranges, std::vector<StaticPropInstance>& out_static_props,
    BspDecalData& out_decal_data);
