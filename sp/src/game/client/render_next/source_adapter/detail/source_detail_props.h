#pragma once

#include "../../core/render_types.h"

#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"
#include "gpu_image.hpp"
#include "materialsystem/MaterialSystemUtil.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

class SourceMaterialManager;
class SourceTextureManager;
struct RenderScene;

// The map's detail sprites (CDetailObjectSystem): read from the detail prop game lumps, and each
// main view turned into the quads Source would emit, back to front. Like Source without
// USE_DETAIL_SHAPES, it draws neither detail models nor shaped sprites.
class SourceDetailProps
{
public:
    void Load();
    void Unload();

    // The world entity names Mapbase's detail material, so CDetailObjectSystem picks it in
    // LevelInitPostEntity; before that the world still holds the previous map's. Called each
    // main view: the first one after loading the level picks it.
    bool NeedsMaterial() const { return !material_resolved_ && !sprites_.empty(); }
    void ResolveMaterial(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
        std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
        SourceMaterialManager& material_manager);

    // The view's sprites in the given leaves (those Source draws them in) within cl_detaildist,
    // that can touch the frustum given by the view basis and the tangents of its half angles.
    void Collect(Vector const& origin, Vector const& forward, Vector const& right, Vector const& up,
        Vector2D const& tan_half_fov, unsigned short const* leaves, int leaf_count,
        std::vector<DetailQuad>& out_quads);

    uint32_t Material() const { return material_; }
    // Runs the detail material's proxies, as binding it would, and copies its animated
    // $basetexturetransform into the scene's material (the detail sprites sway with it).
    void UpdateMaterial(RenderScene& scene);

private:
    struct SpriteDict
    {
        Vector2D ul, lr, tex_ul, tex_lr;
    };
    struct Sprite
    {
        // Fast sprites: the middle of the sprite's lower edge. Others: the lump's origin.
        Vector origin;
        QAngle angles;
        ColorRGBExp32 lighting;
        uint32_t first_style = 0;
        // Fast sprites: the gamma space color, fixed at load.
        uint32_t color = 0;
        uint16_t sprite = 0;
        uint16_t leaf = 0;
        uint8_t style_count = 0;
        uint8_t orientation = 0;
        bool fast = false;
        bool flipped = false;
        float scale = 1.0f;
        float half_width = 0.0f;
        float height = 0.0f;
        float radius = 0.0f;
    };
    struct Visible
    {
        uint32_t index;
        float distance_squared;
        uint8_t alpha;
    };

    DetailQuad MakeQuad(Sprite const& sprite, Vector const& view_origin, uint8_t alpha) const;
    uint32_t ComputeColor(Sprite const& sprite) const;

private:
    // The sprite dictionary as UnserializeDetailSprites keeps it, and with the x coordinates swapped.
    std::vector<SpriteDict> dict_;
    std::vector<SpriteDict> dict_flipped_;
    std::vector<Sprite> sprites_;
    std::vector<std::pair<ColorRGBExp32, uint8_t>> styles_;
    // The sprites sorted by leaf, and each leaf's range.
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> leaves_; // leaf: sprite range
    std::vector<Visible> visible_;
    uint32_t material_ = 0;
    CMaterialReference source_material_; // only when it has proxies to run
    bool material_resolved_ = false;
};
