#include "cbase.h"
#include "source_decal_manager.h"

#include "../decal_geometry.h"
#include "source_material_manager.h"
#include "source_scene_utils.h"
#include "iefx.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace
{
constexpr uint32_t kPoolVertexCount = 1u << 16;
constexpr uint32_t kPoolIndexCount = 3u << 16;
constexpr size_t kMaxPendingDecals = 512;

struct PendingDecal
{
    std::string material_name;
    Vector position;
    Vector s_axis;
    bool has_s_axis = false;
    color32 color = {255, 255, 255, 255};
};

std::vector<PendingDecal> g_pending_decals;

// Forwards every call to the engine and records the decals shot at the world, which the
// engine would otherwise only draw inside the world pass RenderNext replaces.
class RenderNextEfx final : public IVEfx
{
public:
    explicit RenderNextEfx(IVEfx* engine_efx) : engine_(engine_efx) {}

    IVEfx* Engine() const { return engine_; }

    int Draw_DecalIndexFromName(char* name) override { return engine_->Draw_DecalIndexFromName(name); }

    void DecalShoot(int texture_index, int entity, model_t const* model, Vector const& model_origin,
        QAngle const& model_angles, Vector const& position, Vector const* s_axis, int flags) override
    {
        engine_->DecalShoot(texture_index, entity, model, model_origin, model_angles, position, s_axis, flags);
        Record(texture_index, entity, position, s_axis, color32{255, 255, 255, 255});
    }

    void DecalColorShoot(int texture_index, int entity, model_t const* model, Vector const& model_origin,
        QAngle const& model_angles, Vector const& position, Vector const* s_axis, int flags,
        color32 const& color) override
    {
        engine_->DecalColorShoot(texture_index, entity, model, model_origin, model_angles, position, s_axis, flags, color);
        Record(texture_index, entity, position, s_axis, color);
    }

    void PlayerDecalShoot(IMaterial* material, void* userdata, int entity, model_t const* model,
        Vector const& model_origin, QAngle const& model_angles, Vector const& position, Vector const* s_axis,
        int flags, color32 const& color) override
    {
        engine_->PlayerDecalShoot(material, userdata, entity, model, model_origin, model_angles, position, s_axis,
            flags, color);
    }

    dlight_t* CL_AllocDlight(int key) override { return engine_->CL_AllocDlight(key); }
    dlight_t* CL_AllocElight(int key) override { return engine_->CL_AllocElight(key); }
    int CL_GetActiveDLights(dlight_t* list[MAX_DLIGHTS]) override { return engine_->CL_GetActiveDLights(list); }
    char const* Draw_DecalNameFromIndex(int index) override { return engine_->Draw_DecalNameFromIndex(index); }
    dlight_t* GetElightByKey(int key) override { return engine_->GetElightByKey(key); }

private:
    void Record(int texture_index, int entity, Vector const& position, Vector const* s_axis, color32 const& color)
    {
        // Only the world is decaled here; brush entities and models keep their engine decals.
        if (entity != 0)
            return;
        char const* name = engine_->Draw_DecalNameFromIndex(texture_index);
        if (!name || !name[0])
            return;
        if (g_pending_decals.size() >= kMaxPendingDecals)
            g_pending_decals.erase(g_pending_decals.begin());
        PendingDecal decal;
        decal.material_name = name;
        decal.position = position;
        decal.has_s_axis = s_axis != nullptr;
        if (s_axis)
            decal.s_axis = *s_axis;
        decal.color = color;
        g_pending_decals.push_back(std::move(decal));
    }

    IVEfx* engine_;
};

void InstallEffectsHook()
{
    static RenderNextEfx* hook = nullptr;
    if (!effects || effects == hook)
        return;
    delete hook;
    hook = new RenderNextEfx(effects);
    effects = hook;
}

bool RangesOverlap(uint32_t a_first, uint32_t a_count, uint32_t b_first, uint32_t b_count)
{
    return a_first < b_first + b_count && b_first < a_first + a_count;
}
}

bool SourceDecalManager::ResolveMaterial(char const* material_name, gpu::DevicePtr const& device,
    gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    RenderScene& scene, SourceTextureManager& texture_manager, SourceMaterialManager& material_manager,
    DecalMaterial& out_material)
{
    auto existing = materials_.find(material_name);
    if (existing != materials_.end())
    {
        out_material = existing->second;
        return out_material.width > 0.0f;
    }

    DecalMaterial material;
    IMaterial* source_material = materials->FindMaterial(material_name, TEXTURE_GROUP_DECAL, false);
    if (source_material && !source_material->IsErrorMaterial())
    {
        // R_DecalShoot: the decal covers the material's mapping size in world units, times $decalscale.
        float scale = 1.0f;
        bool found = false;
        IMaterialVar* scale_var = source_material->FindVar("$decalscale", &found, false);
        if (found && scale_var && scale_var->IsDefined())
            scale = scale_var->GetFloatValue();
        material.width = source_material->GetMappingWidth() * scale;
        material.height = source_material->GetMappingHeight() * scale;
        // Subrect materials ("Subrect" vmt) map their own size onto a rectangle of a page material.
        IMaterial* page = source_material->InMaterialPage() ? source_material->GetMaterialPage() : nullptr;
        if (page)
        {
            source_material->GetMaterialOffset(material.uv_offset);
            source_material->GetMaterialScale(material.uv_scale);
        }
        material.material_index = material_manager.LoadMaterial(device, cmd_buffer, image_layouts, scene,
            texture_manager, page ? page->GetName() : material_name);
    }
    materials_.emplace(material_name, material);
    out_material = material;
    return material.width > 0.0f && material.height > 0.0f;
}

void SourceDecalManager::BuildGeometry(RenderScene const& scene, Vector const& position, Vector const* s_axis,
    DecalMaterial const& material, std::vector<Vertex>& out_vertices, std::vector<uint32_t>& out_indices,
    std::vector<Piece>& out_pieces, Vector* out_normal) const
{
    float nearest_distance = FLT_MAX;
    float const radius = 0.5f * std::sqrt(material.width * material.width + material.height * material.height);
    float const inv_width = 1.0f / material.width;
    float const inv_height = 1.0f / material.height;
    std::vector<DecalClipVertex> polygon;
    std::vector<DecalClipVertex> scratch;

    for (DecalSurface const& surface : surfaces_)
    {
        if (position.x + radius < surface.mins.x || position.x - radius > surface.maxs.x
            || position.y + radius < surface.mins.y || position.y - radius > surface.maxs.y
            || position.z + radius < surface.mins.z || position.z - radius > surface.maxs.z)
            continue;

        Vertex const* vertices = scene.vertices.Data() + surface.first_vertex;
        uint32_t const* indices = scene.indices.Data() + surface.first_index;
        if (!surface.displacement)
        {
            // Only surfaces in front of the impact, within the decal's reach (R_DecalNode).
            float const distance = DotProduct(position - vertices[indices[0]].pos, surface.normal);
            if (distance > radius || distance < -1.0f)
                continue;
        }

        Vector basis_s, basis_t;
        ComputeDecalBasis(surface.normal, s_axis, basis_s, basis_t);
        uint32_t const piece_first_index = static_cast<uint32_t>(out_indices.size());
        uint32_t const piece_first_vertex = static_cast<uint32_t>(out_vertices.size());
        for (uint32_t tri = 0; tri + 2 < surface.index_count; tri += 3)
        {
            Vector const& p0 = vertices[indices[tri]].pos;
            Vector const& p1 = vertices[indices[tri + 1]].pos;
            Vector const& p2 = vertices[indices[tri + 2]].pos;
            if (surface.displacement)
            {
                Vector tri_normal = (p2 - p0).Cross(p1 - p0);
                if (DotProduct(tri_normal, surface.normal) <= 0.0f || !tri_normal.NormalizeInPlace())
                    continue;
                float const distance = DotProduct(position - p0, tri_normal);
                if (distance > radius || distance < -radius)
                    continue;
            }

            polygon.clear();
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                DecalClipVertex v;
                v.vertex = vertices[indices[tri + corner]];
                Vector const offset = v.vertex.pos - position;
                v.x = DotProduct(offset, basis_s) * inv_width;
                v.y = DotProduct(offset, basis_t) * inv_height;
                polygon.push_back(v);
            }
            ClipDecalPolygon(polygon, 1.0f, 0.0f, 0.5f, scratch);
            if (polygon.size() >= 3)
                ClipDecalPolygon(polygon, -1.0f, 0.0f, 0.5f, scratch);
            if (polygon.size() >= 3)
                ClipDecalPolygon(polygon, 0.0f, 1.0f, 0.5f, scratch);
            if (polygon.size() >= 3)
                ClipDecalPolygon(polygon, 0.0f, -1.0f, 0.5f, scratch);
            for (DecalClipVertex& v : polygon)
            {
                v.vertex.uv[0] = material.uv_offset[0] + (v.x + 0.5f) * material.uv_scale[0];
                v.vertex.uv[1] = material.uv_offset[1] + (v.y + 0.5f) * material.uv_scale[1];
                v.vertex.blend_weight = 0.0f;
            }
            EmitDecalPolygon(polygon, 0, out_vertices, out_indices);
        }

        uint32_t const index_count = static_cast<uint32_t>(out_indices.size()) - piece_first_index;
        if (index_count != 0)
        {
            out_pieces.push_back({piece_first_index, index_count, surface.lightmap_index});
            float const distance = std::fabs(DotProduct(position - out_vertices[piece_first_vertex].pos, surface.normal));
            if (out_normal && distance < nearest_distance)
            {
                nearest_distance = distance;
                *out_normal = surface.normal;
            }
        }
    }
}

// R_DecalIntersect: a new decal that covers more than r_decal_overlap_area of at least
// r_decal_overlap_count existing decals replaces the one it overlaps least.
void SourceDecalManager::RemoveOverlappedDecal(Decal const& decal)
{
    static ConVarRef r_decal_overlap_count("r_decal_overlap_count");
    static ConVarRef r_decal_overlap_area("r_decal_overlap_area");
    int const max_overlaps = r_decal_overlap_count.IsValid() ? r_decal_overlap_count.GetInt() : 3;
    float const min_area = r_decal_overlap_area.IsValid() ? r_decal_overlap_area.GetFloat() : 0.4f;
    if (max_overlaps <= 0)
        return;

    int count = 0;
    auto victim = decals_.end();
    float victim_area = FLT_MAX;
    for (auto it = decals_.begin(); it != decals_.end(); ++it)
    {
        if (DotProduct(it->normal, decal.normal) < 0.9f
            || std::fabs(DotProduct(it->position - decal.position, decal.normal)) > 1.0f)
            continue;
        // The existing decal's box in the new decal's texture space.
        Vector const offset = it->position - decal.position;
        float const cx = DotProduct(offset, decal.basis_s) / decal.width + 0.5f;
        float const cy = DotProduct(offset, decal.basis_t) / decal.height + 0.5f;
        float const hx = 0.5f * it->width / decal.width;
        float const hy = 0.5f * it->height / decal.height;
        float const min_x = (std::max)(cx - hx, 0.0f), max_x = (std::min)(cx + hx, 1.0f);
        float const min_y = (std::max)(cy - hy, 0.0f), max_y = (std::min)(cy + hy, 1.0f);
        if (min_x >= max_x || min_y >= max_y)
            continue;
        float const area = (max_x - min_x) * (max_y - min_y);
        if (area <= min_area)
            continue;
        ++count;
        if (area <= victim_area)
        {
            victim = it;
            victim_area = area;
        }
    }
    if (count >= max_overlaps && victim != decals_.end())
        decals_.erase(victim);
}

bool SourceDecalManager::Allocate(uint32_t vertex_count, uint32_t index_count, uint32_t& out_vertex, uint32_t& out_index)
{
    if (vertex_count > kPoolVertexCount || index_count > kPoolIndexCount)
        return false;
    if (pool_vertex_cursor_ + vertex_count > kPoolVertexCount)
        pool_vertex_cursor_ = 0;
    if (pool_index_cursor_ + index_count > kPoolIndexCount)
        pool_index_cursor_ = 0;
    out_vertex = pool_first_vertex_ + pool_vertex_cursor_;
    out_index = pool_first_index_ + pool_index_cursor_;
    pool_vertex_cursor_ += vertex_count;
    pool_index_cursor_ += index_count;

    // The pool is a ring: the space handed out now belonged to the oldest decals.
    decals_.erase(std::remove_if(decals_.begin(), decals_.end(), [&](Decal const& decal)
    {
        return RangesOverlap(decal.first_vertex, decal.vertex_count, out_vertex, vertex_count)
            || RangesOverlap(decal.first_index, decal.index_count, out_index, index_count);
    }), decals_.end());
    return true;
}

void SourceDecalManager::BuildWorld(BspDecalData&& decal_data, RenderScene& scene, gpu::DevicePtr const& device,
    gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager)
{
    InstallEffectsHook();
    surfaces_ = std::move(decal_data.surfaces);
    materials_.clear();
    decals_.clear();
    g_pending_decals.clear();

    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<Piece> pieces;
    for (BspStaticDecal const& static_decal : decal_data.static_decals)
    {
        DecalMaterial material;
        if (!ResolveMaterial(static_decal.material_name.c_str(), device, cmd_buffer, image_layouts, scene,
                texture_manager, material_manager, material))
            continue;
        vertices.clear();
        indices.clear();
        pieces.clear();
        BuildGeometry(scene, static_decal.origin, nullptr, material, vertices, indices, pieces);
        if (pieces.empty())
            continue;
        uint32_t const first_vertex = scene.vertices.Append(vertices).offset;
        uint32_t const first_index = scene.indices.Append(indices).offset;
        for (Piece const& piece : pieces)
        {
            uint32_t instance = AddRenderInstance(scene.instances, first_vertex, first_index + piece.first_index,
                piece.index_count, material.material_index, 0, piece.lightmap_index);
            scene.instances.Data()[instance].is_visible = RenderInstance::kDecal;
        }
    }

    pool_first_vertex_ = scene.vertices.Append(std::vector<Vertex>(kPoolVertexCount)).offset;
    pool_first_index_ = scene.indices.Append(std::vector<uint32_t>(kPoolIndexCount, 0u)).offset;
    pool_vertex_cursor_ = 0;
    pool_index_cursor_ = 0;
    pool_ready_ = true;
}

void SourceDecalManager::Update(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager)
{
    if (!pool_ready_)
        return;

    static ConVarRef r_decals("r_decals");
    size_t const max_decals = r_decals.IsValid() ? static_cast<size_t>((std::max)(r_decals.GetInt(), 0)) : 2048;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    for (PendingDecal const& pending : g_pending_decals)
    {
        DecalMaterial material;
        if (!ResolveMaterial(pending.material_name.c_str(), device, cmd_buffer, image_layouts, scene, texture_manager,
                material_manager, material))
            continue;
        Decal decal;
        vertices.clear();
        indices.clear();
        BuildGeometry(scene, pending.position, pending.has_s_axis ? &pending.s_axis : nullptr, material, vertices,
            indices, decal.pieces, &decal.normal);
        if (decal.pieces.empty()
            || !Allocate(static_cast<uint32_t>(vertices.size()), static_cast<uint32_t>(indices.size()),
                decal.first_vertex, decal.first_index))
            continue;
        decal.position = pending.position;
        decal.width = material.width;
        decal.height = material.height;
        ComputeDecalBasis(decal.normal, pending.has_s_axis ? &pending.s_axis : nullptr, decal.basis_s, decal.basis_t);
        RemoveOverlappedDecal(decal);
        decal.vertex_count = static_cast<uint32_t>(vertices.size());
        decal.index_count = static_cast<uint32_t>(indices.size());
        decal.material_index = material.material_index;
        decal.color[0] = pending.color.r / 255.0f;
        decal.color[1] = pending.color.g / 255.0f;
        decal.color[2] = pending.color.b / 255.0f;
        std::copy(vertices.begin(), vertices.end(), scene.vertices.Data() + decal.first_vertex);
        std::copy(indices.begin(), indices.end(), scene.indices.Data() + decal.first_index);
        scene.vertices.MarkDirtyRange(decal.first_vertex, decal.vertex_count);
        scene.indices.MarkDirtyRange(decal.first_index, decal.index_count);
        for (Piece& piece : decal.pieces)
            piece.first_index += decal.first_index;
        decals_.push_back(std::move(decal));
    }
    g_pending_decals.clear();
    while (decals_.size() > max_decals)
        decals_.pop_front();

    for (Decal const& decal : decals_)
    {
        for (Piece const& piece : decal.pieces)
        {
            uint32_t instance = AddRenderInstance(scene.instances, decal.first_vertex, piece.first_index,
                piece.index_count, decal.material_index, 0, piece.lightmap_index, decal.color);
            scene.instances.Data()[instance].is_visible = RenderInstance::kDecal;
        }
    }
}
