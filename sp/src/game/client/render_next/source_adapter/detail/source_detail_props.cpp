#include "cbase.h"
#include "source_detail_props.h"
#include "../materials/source_material_manager.h"
#include "../../core/render_scene.h"
#include "c_world.h"
#include "gamebspfile.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "tier1/utlbuffer.h"

#include <algorithm>
#include <cmath>

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// CDetailObjectSystem's console variables.
extern ConVar cl_detaildist;
extern ConVar cl_detailfade;
extern ConVar cl_fastdetailsprites;
extern ConVar r_DrawDetailProps;

namespace
{
constexpr float kCellSize = 512.0f;
constexpr char const* kDefaultMaterial = "detail/detailsprites";

int32_t CellCoordinate(float value)
{
    return int32_t(std::floor(value / kCellSize));
}

uint64_t CellKey(Vector const& position)
{
    return (uint64_t(uint32_t(CellCoordinate(position.x))) << 32) | uint32_t(CellCoordinate(position.y));
}

bool LoadLump(int lump_id, CUtlMemory<unsigned char>& memory, int& size)
{
    size = engine->GameLumpSize(lump_id);
    if (size <= 0)
        return false;
    memory.EnsureCapacity(size);
    return engine->LoadGameLump(lump_id, memory.Base(), size);
}

// The vertex color bytes of Source's mesh builder.
uint32_t PackGammaColor(float const* color, uint8_t alpha)
{
    auto byte = [](float value) { return uint32_t(uint8_t(Clamp(value, 0.0f, 1.0f) * 255.0f)); };
    return byte(color[0]) | (byte(color[1]) << 8) | (byte(color[2]) << 16) | (uint32_t(alpha) << 24);
}

// DetailObjectIsFastSprite.
bool IsFastSprite(DetailObjectLump_t const& lump)
{
    return cl_fastdetailsprites.GetInt() && lump.m_Type == DETAIL_PROP_TYPE_SPRITE && lump.m_LightStyleCount == 0
        && lump.m_Orientation == 2 && lump.m_ShapeAngle == 0 && lump.m_ShapeSize == 0 && lump.m_SwayAmount == 0;
}
}

void SourceDetailProps::Unload()
{
    dict_.clear();
    dict_flipped_.clear();
    sprites_.clear();
    styles_.clear();
    cells_.clear();
    visible_.clear();
    material_ = 0;
    source_material_ = nullptr;
}

void SourceDetailProps::Load(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager)
{
    Unload();

    // CDetailObjectSystem::LevelInitPreEntity reads only version 4.
    if (engine->GameLumpVersion(GAMELUMP_DETAIL_PROPS) < 4)
        return;
    CUtlMemory<unsigned char> memory;
    int size = 0;
    if (!LoadLump(GAMELUMP_DETAIL_PROPS, memory, size))
        return;

    CUtlBuffer buffer(memory.Base(), size, CUtlBuffer::READ_ONLY);
    // Detail models are not drawn here: skip their dictionary.
    int const model_count = buffer.GetInt();
    buffer.SeekGet(CUtlBuffer::SEEK_CURRENT, model_count * int(sizeof(DetailObjectDictLump_t)));
    int const sprite_count = Max(buffer.GetInt(), 0);
    dict_.resize(sprite_count);
    for (SpriteDict& entry : dict_)
    {
        DetailSpriteDictLump_t lump;
        buffer.Get(&lump, sizeof(lump));
        entry = {lump.m_UL, lump.m_LR, lump.m_TexUL, lump.m_TexLR};
    }

    // CDetailObjectSystem::LevelInitPostEntity (Mapbase): the world's detail material, and the
    // texture coordinates adjusted for a non-square texture by its integer width / height.
    char const* material_name = kDefaultMaterial;
    C_World* world = GetClientWorldEntity();
    if (world && world->GetDetailSpriteMaterial() && *world->GetDetailSpriteMaterial())
        material_name = world->GetDetailSpriteMaterial();
    IMaterial* material = materials->FindMaterial(material_name, TEXTURE_GROUP_OTHER);
    if (material && !material->IsErrorMaterial() && material->GetMappingHeight() > 0)
    {
        float const ratio = float(material->GetMappingWidth() / material->GetMappingHeight());
        if (ratio > 1.0f)
        {
            for (SpriteDict& entry : dict_)
            {
                entry.tex_ul.y *= ratio;
                entry.tex_lr.y *= ratio;
            }
        }
    }
    dict_flipped_ = dict_;
    for (SpriteDict& entry : dict_flipped_)
        std::swap(entry.tex_ul.x, entry.tex_lr.x);

    int const object_count = buffer.GetInt();
    sprites_.reserve(Max(object_count, 0));
    bool flipped = true;
    for (int i = 0; i < object_count && buffer.IsValid(); ++i)
    {
        // UnserializeModels alternates the flip of consecutive objects, models included.
        flipped = !flipped;
        DetailObjectLump_t lump;
        buffer.Get(&lump, sizeof(lump));
        // CDetailModel::DrawSprite draws shaped sprites only with USE_DETAIL_SHAPES.
        if (lump.m_Type != DETAIL_PROP_TYPE_SPRITE || lump.m_DetailModel >= dict_.size())
            continue;

        SpriteDict const& dict = dict_[lump.m_DetailModel];
        Sprite sprite;
        sprite.origin = lump.m_Origin;
        sprite.angles = lump.m_Angles;
        sprite.lighting = lump.m_Lighting;
        sprite.first_style = lump.m_LightStyles;
        sprite.style_count = lump.m_LightStyleCount;
        sprite.sprite = lump.m_DetailModel;
        sprite.orientation = lump.m_Orientation;
        sprite.flipped = flipped;
        sprite.scale = lump.m_flScale;
        sprite.fast = IsFastSprite(lump);
        if (sprite.fast)
        {
            // UnserializeFastSprite with GetSpriteMiddleBottomPosition.
            Vector direction(0, -100, 0);
            QAngle angles;
            VectorAngles(direction, angles);
            Vector dx, dy;
            AngleVectors(angles, nullptr, &dx, &dy);
            Vector2D ul, lr;
            Vector2DMultiply(dict.ul, lump.m_flScale, ul);
            Vector2DMultiply(dict.lr, lump.m_flScale, lr);
            Vector origin = lump.m_Origin + dx * ul.x + dy * ul.y;
            dx *= lr.x - ul.x;
            dy *= lr.y - ul.y;
            sprite.origin = origin + dy + dx * 0.5f;
            sprite.half_width = 0.5f * lump.m_flScale * (dict.lr.x - dict.ul.x);
            sprite.height = lump.m_flScale * (dict.lr.y - dict.ul.y);
            float color[3] = {TexLightToLinear(lump.m_Lighting.r, lump.m_Lighting.exponent),
                TexLightToLinear(lump.m_Lighting.g, lump.m_Lighting.exponent),
                TexLightToLinear(lump.m_Lighting.b, lump.m_Lighting.exponent)};
            engine->LinearToGamma(color, color);
            sprite.color = PackGammaColor(color, 0);
            sprite.radius = sqrtf(sprite.half_width * sprite.half_width + sprite.height * sprite.height);
        }
        else
        {
            float const extent = Max(Max(fabsf(dict.ul.x), fabsf(dict.lr.x)), Max(fabsf(dict.ul.y), fabsf(dict.lr.y)));
            sprite.radius = extent * fabsf(lump.m_flScale) * 1.5f;
        }
        sprites_.push_back(sprite);
    }

    // The sprites' light styles, from the lump the hardware's lightmaps use.
    int const lighting_lump = g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE
        ? GAMELUMP_DETAIL_PROP_LIGHTING_HDR : GAMELUMP_DETAIL_PROP_LIGHTING;
    if (LoadLump(lighting_lump, memory, size))
    {
        CUtlBuffer lighting(memory.Base(), size, CUtlBuffer::READ_ONLY);
        int const count = lighting.GetInt();
        styles_.reserve(Max(count, 0));
        for (int i = 0; i < count && lighting.IsValid(); ++i)
        {
            DetailPropLightstylesLump_t lump;
            lighting.Get(&lump, sizeof(lump));
            styles_.emplace_back(lump.m_Lighting, lump.m_Style);
        }
    }

    if (sprites_.empty())
        return;
    material_ = material_manager.LoadMaterial(device, cmd_buffer, image_layouts, scene, texture_manager, material_name);
    if (material && !material->IsErrorMaterial() && material->HasProxy())
        source_material_ = material;

    // Bucket the sprites in a grid for the per-view distance query.
    std::stable_sort(sprites_.begin(), sprites_.end(),
        [](Sprite const& a, Sprite const& b) { return CellKey(a.origin) < CellKey(b.origin); });
    for (uint32_t i = 0; i < sprites_.size();)
    {
        uint64_t const key = CellKey(sprites_[i].origin);
        uint32_t end = i + 1;
        while (end < sprites_.size() && CellKey(sprites_[end].origin) == key)
            ++end;
        cells_[key] = {i, end};
        i = end;
    }
    DevMsg("RenderNext: %u detail sprites, material %s\n", uint32_t(sprites_.size()), material_name);
}

void SourceDetailProps::UpdateMaterial(RenderScene& scene)
{
    if (!source_material_ || material_ == 0 || material_ >= scene.materials.Size())
        return;
    source_material_->CallBindProxy(nullptr);
    bool found = false;
    IMaterialVar* transform = source_material_->FindVar("$basetexturetransform", &found, false);
    if (!found || !transform || transform->GetType() != MATERIAL_VAR_TYPE_MATRIX)
        return;
    VMatrix const& matrix = transform->GetMatrixValue();
    ::Material& target = scene.materials.Data()[material_];
    bool changed = false;
    for (int row = 0; row < 2; ++row)
    {
        for (int col = 0; col < 4; ++col)
        {
            changed |= target.base_transform[row][col] != matrix[row][col];
            target.base_transform[row][col] = matrix[row][col];
        }
    }
    if (changed)
        scene.materials.MarkDirtyRange(material_, 1);
}

uint32_t SourceDetailProps::ComputeColor(Sprite const& sprite) const
{
    // CDetailModel::GetColorModulation.
    static ConVarRef mat_fullbright("mat_fullbright", true);
    float color[3] = {1.0f, 1.0f, 1.0f};
    if (!(mat_fullbright.IsValid() && mat_fullbright.GetInt() == 1))
    {
        Vector dynamic;
        Vector const normal(1, 0, 0);
        engine->ComputeDynamicLighting(sprite.origin, &normal, dynamic);
        float value = engine->LightStyleValue(0);
        color[0] = dynamic[0] + value * TexLightToLinear(sprite.lighting.r, sprite.lighting.exponent);
        color[1] = dynamic[1] + value * TexLightToLinear(sprite.lighting.g, sprite.lighting.exponent);
        color[2] = dynamic[2] + value * TexLightToLinear(sprite.lighting.b, sprite.lighting.exponent);
        for (uint32_t i = 0; i < sprite.style_count; ++i)
        {
            uint32_t const index = sprite.first_style + i;
            if (index >= styles_.size())
                break;
            ColorRGBExp32 const& lighting = styles_[index].first;
            value = engine->LightStyleValue(styles_[index].second);
            if (value != 0)
            {
                color[0] += value * TexLightToLinear(lighting.r, lighting.exponent);
                color[1] += value * TexLightToLinear(lighting.g, lighting.exponent);
                color[2] += value * TexLightToLinear(lighting.b, lighting.exponent);
            }
        }
        engine->LinearToGamma(color, color);
    }
    return PackGammaColor(color, 0);
}

DetailQuad SourceDetailProps::MakeQuad(Sprite const& sprite, Vector const& view_origin, uint8_t alpha) const
{
    DetailQuad quad;
    // Without USE_DETAIL_SHAPES nothing sways.
    quad.sway.Init();
    if (sprite.fast)
    {
        // CDetailObjectSystem::BuildOutSortedSprites and RenderFastSprites: corners
        // pos + dx, - dy, - 2 dx, + dy with dx facing the view and dy up.
        SpriteDict const& dict = sprite.flipped ? dict_[sprite.sprite] : dict_flipped_[sprite.sprite];
        Vector const offset = sprite.origin - view_origin;
        Vector dx(-offset.y, offset.x, 0.0f);
        VectorNormalizeFast(dx);
        dx *= sprite.half_width;
        quad.origin = sprite.origin + dx;
        quad.height = Vector(0.0f, 0.0f, -sprite.height);
        quad.width = dx * -2.0f;
        quad.uv_ul[0] = dict.tex_lr.x;
        quad.uv_ul[1] = dict.tex_lr.y;
        quad.uv_lr[0] = dict.tex_ul.x;
        quad.uv_lr[1] = dict.tex_ul.y;
        quad.color = sprite.color | (uint32_t(alpha) << 24);
        return quad;
    }

    // CDetailModel::ComputeAngles and DrawTypeSprite.
    SpriteDict const& dict = dict_[sprite.sprite];
    QAngle angles = sprite.angles;
    if (sprite.orientation == 1 || sprite.orientation == 2)
    {
        Vector direction = view_origin - sprite.origin;
        if (sprite.orientation == 2)
            direction.z = 0.0f;
        VectorAngles(direction, angles);
    }
    Vector dx, dy;
    AngleVectors(angles, nullptr, &dx, &dy);
    Vector2D ul, lr;
    Vector2DMultiply(dict.ul, sprite.scale, ul);
    Vector2DMultiply(dict.lr, sprite.scale, lr);
    quad.origin = sprite.origin + dx * ul.x + dy * ul.y;
    quad.width = dx * (lr.x - ul.x);
    quad.height = dy * (lr.y - ul.y);
    Vector2D tex_ul = dict.tex_ul, tex_lr = dict.tex_lr;
    if (!sprite.flipped)
    {
        tex_ul.x = dict.tex_lr.x;
        tex_lr.x = dict.tex_ul.x;
    }
    quad.uv_ul[0] = tex_ul.x;
    quad.uv_ul[1] = tex_ul.y;
    quad.uv_lr[0] = tex_lr.x;
    quad.uv_lr[1] = tex_lr.y;
    quad.color = ComputeColor(sprite) | (uint32_t(alpha) << 24);
    return quad;
}

void SourceDetailProps::Collect(Vector const& origin, Vector const& forward, Vector const& right, Vector const& up,
    Vector2D const& tan_half_fov, std::vector<DetailQuad>& out_quads)
{
    out_quads.clear();
    if (sprites_.empty() || material_ == 0 || r_DrawDetailProps.GetInt() == 0)
        return;

    // BuildDetailObjectRenderLists and SortSpritesBackToFront: the distances shrink with a zoomed FOV.
    float factor = 1.0f;
    if (C_BasePlayer* player = C_BasePlayer::GetLocalPlayer())
        factor = player->GetFOVDistanceAdjustFactor();
    float const detail_distance = cl_detaildist.GetFloat();
    float const max_squared = detail_distance * detail_distance / factor;
    float fade_squared = (detail_distance - cl_detailfade.GetFloat()) / factor;
    fade_squared = fade_squared > 0 ? fade_squared * fade_squared : 0;
    // The fast sprites clamp the fade start below the end.
    float const fast_fade_squared = Min(fade_squared, max_squared - 1);
    float const fast_falloff = 1.0f / (max_squared - fast_fade_squared);
    float const falloff = 255.0f / (max_squared - fade_squared);
    float const max_distance = sqrtf(Max(max_squared, 0.0f));

    float const side_x = sqrtf(1.0f + tan_half_fov.x * tan_half_fov.x);
    float const side_y = sqrtf(1.0f + tan_half_fov.y * tan_half_fov.y);
    visible_.clear();
    int32_t const x0 = CellCoordinate(origin.x - max_distance), x1 = CellCoordinate(origin.x + max_distance);
    int32_t const y0 = CellCoordinate(origin.y - max_distance), y1 = CellCoordinate(origin.y + max_distance);
    for (int32_t x = x0; x <= x1; ++x)
    {
        for (int32_t y = y0; y <= y1; ++y)
        {
            auto const cell = cells_.find((uint64_t(uint32_t(x)) << 32) | uint32_t(y));
            if (cell == cells_.end())
                continue;
            for (uint32_t i = cell->second.first; i < cell->second.second; ++i)
            {
                Sprite const& sprite = sprites_[i];
                Vector const delta = sprite.origin - origin;
                float const distance_squared = delta.LengthSqr();
                if (distance_squared >= max_squared)
                    continue;

                // Source draws the sprites of the leaves in view; keep those that can touch the frustum.
                float const depth = DotProduct(delta, forward);
                float const r = sprite.radius;
                if (depth < -r
                    || fabsf(DotProduct(delta, right)) - tan_half_fov.x * depth > r * side_x
                    || fabsf(DotProduct(delta, up)) - tan_half_fov.y * depth > r * side_y)
                    continue;

                uint8_t alpha = 255;
                if (sprite.fast)
                {
                    // BuildOutSortedSprites culls the sprites behind the view plane.
                    if (depth < 0)
                        continue;
                    float const fade = Clamp((distance_squared - fast_fade_squared) * fast_falloff, 0.0f, 1.0f);
                    alpha = uint8_t(lrintf(255.0f * (1.0f - fade)));
                }
                else if (fade_squared > 0 && distance_squared > fade_squared)
                {
                    alpha = uint8_t(falloff * (max_squared - distance_squared));
                }
                if (alpha == 0)
                    continue;
                visible_.push_back({i, distance_squared, alpha});
            }
        }
    }

    // Source sorts each leaf's sprites and draws the leaves back to front.
    std::sort(visible_.begin(), visible_.end(),
        [](Visible const& a, Visible const& b) { return a.distance_squared > b.distance_squared; });
    out_quads.reserve(visible_.size());
    for (Visible const& entry : visible_)
        out_quads.push_back(MakeQuad(sprites_[entry.index], origin, entry.alpha));
}
