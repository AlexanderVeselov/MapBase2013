#include "cbase.h"
#include "source_decal_manager.h"

#include "decal_geometry.h"
#include "../materials/source_material_manager.h"
#include "../source_scene_utils.h"
#include "iefx.h"
#include "networkstringtable_clientdll.h"
#include "gametrace.h"
#include "engine/ivmodelinfo.h"
#include "model_types.h"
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
        // The texture index is a decal precache table index. The engine's Draw_DecalNameFromIndex
        // indexes its decal dictionary without g_DecalLookup, so after a map change it names
        // another decal; Draw_DecalSetName fills the lookup from this table.
        INetworkStringTable* table = networkstringtable ? networkstringtable->FindTable("decalprecache") : nullptr;
        if (!table || texture_index < 0 || texture_index >= table->GetNumStrings())
            return;
        char const* name = table->GetString(texture_index);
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

// R_DecalShoot_ / R_DecalNode / R_DecalLeaf: planar faces take the decal when the impact lies
// within DECAL_DISTANCE of their plane (on either side); displacements when their bounds touch
// the decal's half size, then per triangle unless the impact is m_Size or more in front of it
// (CDispInfo::TestAddDecalTri). The basis comes from the face's BSP plane (R_DecalVertsClip).
void SourceDecalManager::BuildGeometry(RenderScene const& scene, Vector const& position, Vector const* s_axis,
    DecalMaterial const& material, std::vector<Vertex>& out_vertices, std::vector<uint32_t>& out_indices,
    std::vector<Piece>& out_pieces) const
{
    constexpr float kDecalDistance = 4.0f;
    float const size = 0.5f * (std::max)(material.width, material.height);
    float const inv_width = 1.0f / material.width;
    float const inv_height = 1.0f / material.height;
    std::vector<DecalClipVertex> polygon;
    std::vector<DecalClipVertex> scratch;

    for (uint32_t surface_index = 0; surface_index < surfaces_.size(); ++surface_index)
    {
        DecalSurface const& surface = surfaces_[surface_index];
        if (surface.displacement)
        {
            if (!(position.x - size < surface.maxs.x && position.x + size > surface.mins.x
                && position.y - size < surface.maxs.y && position.y + size > surface.mins.y
                && position.z - size < surface.maxs.z && position.z + size > surface.mins.z))
                continue;
        }
        else if (std::fabs(DotProduct(position, surface.normal) - surface.plane_dist) >= kDecalDistance)
        {
            continue;
        }

        Vertex const* vertices = scene.vertices.At(surface.first_vertex);
        uint32_t const* indices = scene.indices.At(surface.first_index);
        Vector basis_s, basis_t;
        ComputeDecalBasis(surface.normal, s_axis, basis_s, basis_t);
        uint32_t const piece_first_index = static_cast<uint32_t>(out_indices.size());
        for (uint32_t tri = 0; tri + 2 < surface.index_count; tri += 3)
        {
            if (surface.displacement)
            {
                Vector const& p0 = vertices[indices[tri]].pos;
                Vector tri_normal = (vertices[indices[tri + 2]].pos - p0).Cross(vertices[indices[tri + 1]].pos - p0);
                VectorNormalize(tri_normal);
                if (DotProduct(tri_normal, position - p0) >= size)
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
            out_pieces.push_back({surface_index, piece_first_index, index_count});
    }
}

// R_DecalIntersect: before a decal is added to a surface, the existing decals on that surface are
// tested by projecting the new decal's extents into each one's [0,1] decal space. When at least
// r_decal_overlap_count of them are covered by more than r_decal_overlap_area, the one covered
// least is removed.
void SourceDecalManager::RemoveOverlappedDecal(uint32_t surface, Vector const& position, Vector const* s_axis,
    float width, float height)
{
    static ConVarRef r_decal_overlap_count("r_decal_overlap_count");
    static ConVarRef r_decal_overlap_area("r_decal_overlap_area");
    int const max_overlaps = r_decal_overlap_count.IsValid() ? r_decal_overlap_count.GetInt() : 3;
    float const min_area = r_decal_overlap_area.IsValid() ? r_decal_overlap_area.GetFloat() : 0.4f;

    Vector const& normal = surfaces_[surface].normal;
    Vector basis_s, basis_t;
    ComputeDecalBasis(normal, s_axis, basis_s, basis_t);
    Vector const extent_s = basis_s * (width * 0.5f);
    Vector const extent_t = basis_t * (height * 0.5f);

    int count = 0;
    auto victim = decals_.end();
    float victim_area = 2.0f;
    for (auto it = decals_.begin(); it != decals_.end(); ++it)
    {
        if (it->surface != surface)
            continue;
        Vector test_s, test_t;
        ComputeDecalBasis(normal, it->has_s_axis ? &it->s_axis : nullptr, test_s, test_t);
        test_s /= it->width;
        test_t /= it->height;
        float const dx = DotProduct(it->position, test_s);
        float const dy = DotProduct(it->position, test_t);
        Vector2D const decal_min(DotProduct(position - extent_s, test_s) - dx + 0.5f,
            DotProduct(position - extent_t, test_t) - dy + 0.5f);
        Vector2D const decal_max(DotProduct(position + extent_s, test_s) - dx + 0.5f,
            DotProduct(position + extent_t, test_t) - dy + 0.5f);
        Vector2D const union_min((std::max)(decal_min.x, 0.0f), (std::max)(decal_min.y, 0.0f));
        Vector2D const union_max((std::min)(decal_max.x, 1.0f), (std::min)(decal_max.y, 1.0f));
        if (union_min.x < 1.0f && union_min.y < 1.0f && union_max.x > 0.0f && union_max.y > 0.0f)
        {
            float const area = (union_max.x - union_min.x) * (union_max.y - union_min.y);
            if (area > min_area)
            {
                ++count;
                if (victim == decals_.end() || area <= victim_area)
                {
                    victim = it;
                    victim_area = area;
                }
            }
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
        return RangesOverlap(decal.pool_vertex, decal.pool_vertex_count, out_vertex, vertex_count)
            || RangesOverlap(decal.pool_index, decal.pool_index_count, out_index, index_count);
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

    pending_static_decals_ = std::move(decal_data.static_decals);
    static_decal_instances_.clear();
    static_decal_worlds_.clear();

    pool_first_vertex_ = scene.vertices.Append(std::vector<Vertex>(kPoolVertexCount)).offset;
    pool_first_index_ = scene.indices.Append(std::vector<uint32_t>(kPoolIndexCount, 0u)).offset;
    pool_vertex_cursor_ = 0;
    pool_index_cursor_ = 0;
    pool_ready_ = true;
}

// Hits what CDecal::StaticDecal's trace hits: brushes and world, skipping what its
// CTraceFilterValidForDecal ignores (props, weapons, items) and invisible entities.
class StaticDecalTraceFilter final : public CTraceFilter
{
public:
    bool ShouldHitEntity(IHandleEntity* handle, int) override
    {
        if (staticpropmgr && staticpropmgr->IsStaticProp(handle))
            return false;
        C_BaseEntity* entity = EntityFromEntityHandle(handle);
        if (!entity)
            return true;
        if (entity->IsEffectActive(EF_NODRAW))
            return false;
        model_t const* model = entity->GetModel();
        return !model || modelinfo->GetModelType(model) == mod_brush;
    }
};

void SourceDecalManager::BuildStaticDecals(RenderScene& scene, gpu::DevicePtr const& device,
    gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager)
{
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<Piece> pieces;
    StaticDecalTraceFilter filter;
    for (BspStaticDecal const& static_decal : pending_static_decals_)
    {
        // Decals that land on an entity follow it in the engine; only world decals are built here.
        trace_t trace;
        UTIL_TraceLine(static_decal.origin - Vector(5, 5, 5), static_decal.origin + Vector(5, 5, 5), MASK_SOLID,
            &filter, &trace);
        if (trace.m_pEnt && !trace.m_pEnt->IsWorld())
            continue;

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
            RenderInstance instance = {};
            instance.vertex_offset = first_vertex;
            instance.index_offset = first_index + piece.first_index;
            instance.index_count = piece.index_count;
            instance.material_index = material.material_index;
            instance.lightmap_index = surfaces_[piece.surface].lightmap_index;
            instance.is_visible = RenderInstance::kDecal;
            static_decal_instances_.push_back(instance);
            static_decal_worlds_.push_back(surfaces_[piece.surface].world);
        }
    }
    pending_static_decals_.clear();
}

void SourceDecalManager::Update(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager)
{
    if (!pool_ready_)
        return;

    if (!pending_static_decals_.empty())
        BuildStaticDecals(scene, device, cmd_buffer, image_layouts, texture_manager, material_manager);
    if (scene.partition.Count())
    {
        scene.instance_worlds.resize(scene.instances.Size());
        scene.instance_worlds.insert(scene.instance_worlds.end(), static_decal_worlds_.begin(), static_decal_worlds_.end());
    }
    scene.instances.Append(static_decal_instances_.begin(), static_decal_instances_.end());

    static ConVarRef r_decals("r_decals");
    size_t const max_decals = r_decals.IsValid() ? static_cast<size_t>((std::max)(r_decals.GetInt(), 0)) : 2048;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<Piece> pieces;
    for (PendingDecal const& pending : g_pending_decals)
    {
        DecalMaterial material;
        if (!ResolveMaterial(pending.material_name.c_str(), device, cmd_buffer, image_layouts, scene, texture_manager,
                material_manager, material))
            continue;
        Vector const* s_axis = pending.has_s_axis ? &pending.s_axis : nullptr;
        vertices.clear();
        indices.clear();
        pieces.clear();
        BuildGeometry(scene, pending.position, s_axis, material, vertices, indices, pieces);
        uint32_t pool_vertex = 0, pool_index = 0;
        if (pieces.empty()
            || !Allocate(static_cast<uint32_t>(vertices.size()), static_cast<uint32_t>(indices.size()), pool_vertex,
                pool_index))
            continue;
        std::copy(vertices.begin(), vertices.end(), scene.vertices.At(pool_vertex));
        std::copy(indices.begin(), indices.end(), scene.indices.At(pool_index));
        scene.vertices.MarkDirtyRange(pool_vertex, static_cast<uint32_t>(vertices.size()));
        scene.indices.MarkDirtyRange(pool_index, static_cast<uint32_t>(indices.size()));

        for (Piece const& piece : pieces)
        {
            RemoveOverlappedDecal(piece.surface, pending.position, s_axis, material.width, material.height);
            Decal decal;
            decal.surface = piece.surface;
            decal.first_vertex = pool_vertex;
            decal.first_index = pool_index + piece.first_index;
            decal.index_count = piece.index_count;
            decal.pool_vertex = pool_vertex;
            decal.pool_vertex_count = static_cast<uint32_t>(vertices.size());
            decal.pool_index = pool_index;
            decal.pool_index_count = static_cast<uint32_t>(indices.size());
            decal.material_index = material.material_index;
            decal.color[0] = pending.color.r / 255.0f;
            decal.color[1] = pending.color.g / 255.0f;
            decal.color[2] = pending.color.b / 255.0f;
            decal.position = pending.position;
            decal.has_s_axis = pending.has_s_axis;
            decal.s_axis = pending.s_axis;
            decal.width = material.width;
            decal.height = material.height;
            decals_.push_back(decal);
        }
    }
    g_pending_decals.clear();
    while (decals_.size() > max_decals)
        decals_.pop_front();

    for (Decal const& decal : decals_)
    {
        uint32_t instance = AddRenderInstance(scene.instances, decal.first_vertex, decal.first_index, decal.index_count,
            decal.material_index, 0, surfaces_[decal.surface].lightmap_index, decal.color);
        scene.SetInstanceWorld(instance, surfaces_[decal.surface].world);
        scene.instances.Data()[instance].is_visible = RenderInstance::kDecal;
    }
}
