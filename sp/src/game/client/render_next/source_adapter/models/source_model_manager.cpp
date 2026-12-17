#include "cbase.h"
#include "../../core/frame_timing.h"
#include "source_model_manager.h"
#include "../bsp/bsp_types.h"
#include "../materials/source_material_manager.h"

#include "bone_setup.h"
#include "datacache/imdlcache.h"
#include "engine/ivmodelinfo.h"
#include "qlimits.h"
#include "model_types.h"
#include "istudiorender.h"
#include "filesystem.h"
#include "gamebspfile.h"
#include "materialsystem/hardwareverts.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "tier1/utlbuffer.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/materialsystem_config.h"
#include "optimize.h"
#include "../source_scene_utils.h"
#include "../lighting/source_light_adapter.h"
#include "../lighting/source_static_prop_lighting.h"
#include "dlight.h"
#include "iefx.h"
#include "engine/IEngineTrace.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>

namespace
{
void ReadColorGroups(CUtlBuffer& file, uint32_t checksum, uint32_t lod,
    std::vector<HardwareVerts::MeshHeader_t>& groups)
{
    using namespace HardwareVerts;
    size_t size = file.TellPut();
    if (size < sizeof(FileHeader_t))
        return;
    auto const* header = static_cast<FileHeader_t const*>(file.Base());
    if (header->m_nVersion != VHV_VERSION || header->m_nChecksum != checksum
        || header->m_nVertexFlags != VERTEX_COLOR || header->m_nVertexSize != sizeof(uint32_t)
        || header->m_nMeshes <= 0 || size_t(header->m_nMeshes) > (size - sizeof(*header)) / sizeof(MeshHeader_t))
        return;

    size_t start = sizeof(*header) + header->m_nMeshes * sizeof(MeshHeader_t);
    uint32_t remaining = header->m_nVertexes;
    for (int i = 0; i < header->m_nMeshes; ++i)
    {
        auto const& mesh = *header->pMesh(i);
        if (mesh.m_nOffset < start || mesh.m_nOffset > size || mesh.m_nVertexes > remaining
            || mesh.m_nVertexes > (size - mesh.m_nOffset) / sizeof(uint32_t))
        {
            groups.clear();
            return;
        }
        start = mesh.m_nOffset + mesh.m_nVertexes * sizeof(uint32_t);
        remaining -= mesh.m_nVertexes;
        if (mesh.m_nLod == lod)
            groups.push_back(mesh);
    }
    if (remaining)
        groups.clear();
}

uint32_t FindOrAddMaterial(std::unordered_map<std::string, uint32_t>& material_indices, std::string const& material_name,
    RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager)
{
    if (material_name.empty())
    {
        return 0;
    }

    auto existing = material_indices.find(material_name);
    if (existing != material_indices.end())
    {
        return existing->second;
    }

    uint32_t material_index = material_manager.LoadMaterial(device, cmd_buffer, image_layouts, scene, texture_manager,
        material_name.c_str());
    material_indices.emplace(material_name, material_index);
    return material_index;
}

Vertex MakeStudioMeshVertex(Vector const& position, Vector const& normal, Vector2D const& texcoord,
    float fallback_lightmap_u, float fallback_lightmap_v)
{
    Vertex vertex = {};
    VectorCopy(position, vertex.pos);
    VectorCopy(normal, vertex.normal);
    vertex.uv[0] = texcoord.x;
    vertex.uv[1] = texcoord.y;
    vertex.lightmap_uv[0] = fallback_lightmap_u;
    vertex.lightmap_uv[1] = fallback_lightmap_v;
    return vertex;
}

void FillStudioBoneData(mstudioboneweight_t const& bone_weights, Vertex& out_vertex)
{
    float weight_sum = 0.0f;
    int num_bones = (std::max)(0, (std::min)(static_cast<int>(bone_weights.numbones), 4));
    for (int bone_index = 0; bone_index < num_bones; ++bone_index)
    {
        out_vertex.bone_indices[bone_index] = static_cast<uint32_t>(bone_weights.bone[bone_index]);
        out_vertex.bone_weights[bone_index] = bone_weights.weight[bone_index];
        weight_sum += bone_weights.weight[bone_index];
    }

    if (num_bones == 1 && weight_sum == 0.0f)
    {
        out_vertex.bone_weights[0] = 1.0f;
        return;
    }

    if (num_bones > 0 && weight_sum < 1.0f)
    {
        out_vertex.bone_weights[num_bones - 1] += 1.0f - weight_sum;
    }
}

void ApplyFallbackLightmapUvs(std::vector<Vertex>& io_vertices, RenderScene const& scene)
{
    float fallback_lightmap_u = 0.5f / static_cast<float>((std::max)(scene.lightmap_atlas.width, 1));
    float fallback_lightmap_v = 0.5f / static_cast<float>((std::max)(scene.lightmap_atlas.height, 1));

    for (Vertex& vertex : io_vertices)
    {
        vertex.lightmap_uv[0] = fallback_lightmap_u;
        vertex.lightmap_uv[1] = fallback_lightmap_v;
    }
}

std::string BuildModelCacheKey(char const* model_name, int skin)
{
    return std::string(model_name ? model_name : "") + "#" + std::to_string(skin);
}

}

namespace
{
// Source model lighting state (engine lightcache.cpp): an ambient cube plus up to r_worldlights
// local lights evaluated per vertex (common_vs_fxc.h DoLighting). The engine only exposes the
// cube with its own local lights folded out, so the local lights are rebuilt from the BSP.
struct LocalLightCandidate
{
    dworldlight_t const* light;
    Vector color;     // intensity scaled by the light style
    float rank;       // intensity reaching the model, used to pick the strongest lights
    Vector fold;      // light reaching the lighting origin (ratio * color), for the cube fold
    Vector direction; // lighting origin to light
    bool selectable;  // false for the shadow-mapped sun, which is only folded out of the cube
};

// Engine_WorldLightDistanceFalloff (Valve, see game/client/worldlight.cpp).
float WorldLightDistanceFalloff(dworldlight_t const& light, Vector const& delta)
{
    float dist2 = delta.LengthSqr();
    switch (light.type)
    {
    case emit_surface:
        if (light.radius != 0.0f && dist2 > light.radius * light.radius)
            return 0.0f;
        return 1.0f / (std::max)(dist2, 1.0f);
    case emit_point:
    case emit_spotlight:
    {
        float dist = sqrtf(dist2);
        if (light.radius != 0.0f && dist > light.radius)
            return 0.0f;
        float denominator = light.constant_attn + light.linear_attn * dist + light.quadratic_attn * dist2;
        return denominator > 0.0f ? 1.0f / denominator : 0.0f;
    }
    default:
        return 1.0f;
    }
}

// LightIntensityAndDirectionAtPoint without the occlusion test.
float WorldLightRatio(dworldlight_t const& light, Vector const& point, Vector& out_direction)
{
    Vector delta = light.origin - point;
    float ratio = WorldLightDistanceFalloff(light, delta);
    if (ratio <= 0.0f)
        return 0.0f;
    out_direction = delta;
    VectorNormalize(out_direction);
    float dot = -DotProduct(out_direction, light.normal);
    if (light.type == emit_surface)
        return dot > 0.0f ? ratio * dot : 0.0f;
    if (light.type == emit_spotlight)
    {
        if (dot <= light.stopdot2)
            return 0.0f;
        if (dot <= light.stopdot)
        {
            float fringe = (dot - light.stopdot2) / (light.stopdot - light.stopdot2);
            ratio *= (light.exponent != 0.0f && light.exponent != 1.0f) ? powf(fringe, light.exponent) : fringe;
        }
    }
    return ratio;
}

// Distance (squared) beyond which a light adds less than one LinearToLightmap step (1/1024,
// with headroom for bright light styles); such lights never matter and are skipped untraced.
std::vector<float> const& WorldLightRangesSquared(std::vector<dworldlight_t> const& lights)
{
    static std::vector<float> ranges;
    static dworldlight_t const* cached_data = nullptr;
    static size_t cached_count = 0;
    if (cached_data == lights.data() && cached_count == lights.size())
        return ranges;
    cached_data = lights.data();
    cached_count = lights.size();
    ranges.assign(lights.size(), FLT_MAX);
    for (size_t i = 0; i < lights.size(); ++i)
    {
        dworldlight_t const& light = lights[i];
        float peak = (std::max)(light.intensity.x, (std::max)(light.intensity.y, light.intensity.z));
        float limit = peak * 2.0f * 1024.0f; // falloff denominator where the light drops below 1/1024
        float distance = FLT_MAX;
        if (light.type == emit_surface)
            distance = sqrtf(limit);
        else if (light.type == emit_point || light.type == emit_spotlight)
        {
            float c = light.constant_attn, l = light.linear_attn, q = light.quadratic_attn;
            if (c == 0.0f && l == 0.0f && q == 0.0f)
                c = 1.0f;
            if (limit <= c)
                distance = 0.0f;
            else if (q > 0.0f)
                distance = (-l + sqrtf(l * l + 4.0f * q * (limit - c))) / (2.0f * q);
            else if (l > 0.0f)
                distance = (limit - c) / l;
        }
        if (light.radius > 0.0f && (light.type == emit_surface || light.type == emit_point || light.type == emit_spotlight))
            distance = (std::min)(distance, light.radius);
        ranges[i] = distance >= 1e18f ? FLT_MAX : distance * distance;
    }
    return ranges;
}

bool WorldLightVisible(Vector const& point, Vector const& light_origin)
{
    CTraceFilterWorldOnly world_only;
    Ray_t ray;
    ray.Init(point, light_origin);
    trace_t trace;
    enginetrace->TraceRay(ray, MASK_OPAQUE, &world_only, &trace);
    return trace.fraction >= 0.99f;
}

bool SkyVisible(Vector const& point, Vector const& to_light)
{
    CTraceFilterWorldOnly world_only;
    Ray_t ray;
    ray.Init(point, point + to_light * MAX_TRACE_LENGTH);
    trace_t trace;
    enginetrace->TraceRay(ray, MASK_OPAQUE, &world_only, &trace);
    return (trace.surface.flags & (SURF_SKY | SURF_SKY2D)) != 0;
}

void AppendFloat4(MirroredBuffer<AmbientCubeColorData>& out, float x, float y, float z, float w)
{
    AmbientCubeColorData data;
    data.color[0] = x;
    data.color[1] = y;
    data.color[2] = z;
    data.color[3] = w;
    out.Append(data);
}
}

uint32_t AppendAmbientCube(Vector const& world_position, bool ambient_boost, RenderScene& io_scene)
{
    // The engine's own light cache for dynamic models, when the world data is loaded.
    {
        dlight_t* active_dlights[MAX_DLIGHTS];
        bool const dynamic_lights = effects && effects->CL_GetActiveDLights(active_dlights) != 0;
        uint32_t offset;
        if (AppendDynamicModelLighting(world_position, ambient_boost, dynamic_lights, io_scene, offset))
            return offset;
    }
    static Vector const axes[6] = {Vector(1, 0, 0), Vector(-1, 0, 0), Vector(0, 1, 0),
        Vector(0, -1, 0), Vector(0, 0, 1), Vector(0, 0, -1)};
    static ConVarRef r_worldlights("r_worldlights");
    Vector cube[6];
    for (Vector& color : cube)
        color.Init(1.0f, 1.0f, 1.0f);
    std::vector<LocalLightCandidate> selected;
    bool sun_visible = false;
    if (engine)
    {
        // ComputeLighting with a normal returns the cube plus the engine's own local lights.
        for (int i = 0; i < 6; ++i)
            engine->ComputeLighting(world_position, &axes[i], false, cube[i]);

        bool const shadowed_sun = !io_scene.shadowmap_textures.empty();
        std::vector<LocalLightCandidate> candidates;
        std::vector<dworldlight_t> const& world_lights = GetSourceWorldLights();
        std::vector<float> const& ranges_squared = WorldLightRangesSquared(world_lights);
        for (size_t light_index = 0; light_index < world_lights.size(); ++light_index)
        {
            dworldlight_t const& light = world_lights[light_index];
            if (light.type != emit_point && light.type != emit_spotlight && light.type != emit_surface
                && light.type != emit_skylight)
                continue;
            if (light.type != emit_skylight && world_position.DistToSqr(light.origin) > ranges_squared[light_index])
                continue;
            float style = light.style == 0 ? 1.0f : engine->LightStyleValue(light.style);
            if (style <= 0.0f)
                continue;
            LocalLightCandidate candidate = {&light, light.intensity * style, 0.0f, vec3_origin, vec3_origin, true};
            if (light.type == emit_skylight)
            {
                candidate.direction = -light.normal;
                // With shadow maps the sun is added by the shader (EvaluateShadowedModelLighting);
                // sort it first so it is always folded out.
                candidate.selectable = !shadowed_sun;
                candidate.rank = shadowed_sun ? FLT_MAX : candidate.color.x + candidate.color.y + candidate.color.z;
                candidate.fold = candidate.color;
                candidates.push_back(candidate);
                continue;
            }

            float point_ratio = WorldLightRatio(light, world_position, candidate.direction);
            candidate.fold = candidate.color * point_ratio;
            if (point_ratio * VectorMaximum(candidate.color) < 1.0f / 1024.0f)
                continue;
            candidate.rank = point_ratio * (candidate.color.x + candidate.color.y + candidate.color.z);
            candidates.push_back(candidate);
        }

        std::sort(candidates.begin(), candidates.end(),
            [](LocalLightCandidate const& a, LocalLightCandidate const& b) { return a.rank > b.rank; });
        int const max_lights = (std::min)(r_worldlights.IsValid() ? r_worldlights.GetInt() : 4, 4);
        // Occluded candidates are skipped; bound the visibility traces per model so a room full of
        // lights behind walls stays cheap. The rest stay folded in the engine's cube.
        constexpr int kMaxVisibilityTests = 12;
        int visibility_tests = 0;
        for (LocalLightCandidate& candidate : candidates)
        {
            dworldlight_t const& light = *candidate.light;
            bool const sky = light.type == emit_skylight;
            bool const selectable = candidate.selectable;
            if (selectable && (int(selected.size()) >= max_lights || visibility_tests >= kMaxVisibilityTests))
                break;
            ++visibility_tests;
            bool const visible = sky ? SkyVisible(world_position, candidate.direction)
                : WorldLightVisible(world_position, light.origin);
            if (!visible)
                continue;
            sun_visible |= sky;

            // The engine's sample at the origin already contains this light (as one of its local
            // lights or folded into the cube, with the same N.L weights); take it out before it is
            // added back per vertex, or by the shadowed sun pass.
            for (int i = 0; i < 6; ++i)
            {
                cube[i] -= candidate.fold * (std::max)(DotProduct(axes[i], candidate.direction), 0.0f);
                cube[i] = cube[i].Max(vec3_origin);
            }
            if (selectable)
                selected.push_back(candidate);
        }
    }

    dworldlight_t const* lights[4];
    Vector colors[4];
    int count = 0;
    for (LocalLightCandidate const& candidate : selected)
    {
        lights[count] = candidate.light;
        colors[count] = candidate.color;
        ++count;
    }
    return AppendLightingBlock(cube, lights, colors, count, io_scene, sun_visible);
}

uint32_t AppendLightingBlock(Vector const (&cube)[6], dworldlight_t const* const* lights, Vector const* colors,
    int count, RenderScene& io_scene, bool sun_visible, bool tag_local_ids)
{
    // Layout: 6 cube faces (w of the first = local light count), then 4 float4 per local light.
    MirroredBuffer<AmbientCubeColorData>& out = io_scene.ambient_cubes;
    uint32_t ambient_cube_offset = out.Size();
    for (int i = 0; i < 6; ++i)
        AppendFloat4(out, cube[i].x, cube[i].y, cube[i].z, i == 0 ? float(count) : float(i == 1 && sun_visible));
    for (int light_index = 0; light_index < count; ++light_index)
    {
        dworldlight_t const& light = *lights[light_index];
        Vector const& color = colors[light_index];
        // WorldLightToMaterialLight: surfaces are 180 degree spotlights.
        float type = light.type == emit_skylight ? 2.0f : (light.type == emit_point ? 0.0f : 1.0f);
        float atten0 = light.constant_attn, atten1 = light.linear_attn, atten2 = light.quadratic_attn;
        float theta = 0.0f, phi = 0.0f, falloff = 1.0f;
        if (light.type == emit_surface)
        {
            atten0 = 0.0f;
            atten1 = 0.0f;
            atten2 = 1.0f;
            theta = phi = float(M_PI);
        }
        else if (light.type == emit_spotlight)
        {
            theta = 2.0f * acosf(light.stopdot);
            phi = 2.0f * acosf(light.stopdot2);
            falloff = light.exponent != 0.0f ? light.exponent : 1.0f;
        }
        if (atten0 == 0.0f && atten1 == 0.0f && atten2 == 0.0f)
            atten0 = 1.0f;
        // CShaderAPIDx8::SetLight keeps theta 1e-3 inside phi, and CommitVertexShaderLighting packs
        // stopdot, stopdot2 and 1 / (stopdot - stopdot2). A surface light's cone is then a step at
        // 90 degrees, not a cosine falloff.
        phi = (std::min)(phi, float(M_PI));
        if (theta - phi > -1e-3f)
            theta = phi - 1e-3f;
        float const theta_dot = cosf(theta * 0.5f);
        float const phi_dot = cosf(phi * 0.5f);
        float const spot_scale = theta_dot > phi_dot ? 1.0f / (theta_dot - phi_dot) : 0.0f;
        // Keep the original material-light type in the low two bits. Static
        // lighting blocks can outlive an atlas assignment, so store a BSP ID.
        if (tag_local_ids && light.style == 0 && light.type != emit_skylight)
        {
            auto id = io_scene.local_ids.find(std::make_tuple(light.origin.x, light.origin.y, light.origin.z, int(light.type)));
            if (id != io_scene.local_ids.end()) type += float(id->second * 4);
        }
        AppendFloat4(out, color.x, color.y, color.z, type);
        AppendFloat4(out, light.origin.x, light.origin.y, light.origin.z, falloff);
        AppendFloat4(out, light.normal.x, light.normal.y, light.normal.z, phi_dot);
        AppendFloat4(out, atten0, atten1, atten2, spot_scale);
    }

    return ambient_cube_offset;
}

namespace
{

uint32_t ResolveMaterialIndex(studiohdr_t const& studio_hdr, studioloddata_t const& lod_data,
    mstudiomesh_t const& mesh, int skin, RenderScene& scene, gpu::DevicePtr const& device,
    gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager,
    std::unordered_map<std::string, uint32_t>& material_indices)
{
    int material_slot = mesh.material;
    int num_skin_refs = studio_hdr.numskinref;
    int num_skin_families = studio_hdr.numskinfamilies;
    if (num_skin_refs > 0 && num_skin_families > 0)
    {
        int clamped_skin = (std::max)(0, (std::min)(skin, num_skin_families - 1));
        material_slot = *studio_hdr.pSkinref(clamped_skin * num_skin_refs + mesh.material);
    }

    IMaterial* material = nullptr;
    if (material_slot >= 0 && material_slot < lod_data.numMaterials)
    {
        material = lod_data.ppMaterials[material_slot];
    }

    return FindOrAddMaterial(material_indices, material ? material->GetName() : "", scene, device, cmd_buffer,
        image_layouts, texture_manager, material_manager);
}

void AppendTriangleIndices(std::vector<uint32_t>& io_indices, uint32_t a, uint32_t b, uint32_t c)
{
    if (a == b || b == c || a == c)
    {
        return;
    }

    io_indices.push_back(a);
    io_indices.push_back(b);
    io_indices.push_back(c);
}

void AppendStripAsTriangleList(std::vector<uint32_t>& io_indices, std::vector<uint32_t> const& strip_vertices,
    bool is_triangle_strip)
{
    if (strip_vertices.size() < 3)
    {
        return;
    }

    if (!is_triangle_strip)
    {
        for (size_t index = 0; index + 2 < strip_vertices.size(); index += 3)
        {
            AppendTriangleIndices(io_indices, strip_vertices[index + 0], strip_vertices[index + 1], strip_vertices[index + 2]);
        }
        return;
    }

    for (size_t index = 2; index < strip_vertices.size(); ++index)
    {
        uint32_t a = strip_vertices[index - 2];
        uint32_t b = strip_vertices[index - 1];
        uint32_t c = strip_vertices[index - 0];
        if ((index & 1) == 0)
        {
            AppendTriangleIndices(io_indices, a, b, c);
        }
        else
        {
            AppendTriangleIndices(io_indices, b, a, c);
        }
    }
}
}

bool SourceModelManager::AppendInstanceRanges(std::vector<ModelMeshRange> const& cached_instances, int body,
    matrix3x4_t const& model_to_world,
    Vector const* lighting_origin, uint32_t bone_offset, uint32_t bone_count, RenderScene& io_scene, float const* modulation, StaticPropInstance const* prop,
    StudioModelPose const* pose)
{
    if (cached_instances.empty() || (prop && !lighting_origin))
    {
        return false;
    }

    auto selected = [body](ModelMeshRange const& range)
    {
        int index = range.bodygroup_base > 0
            ? ((std::max)(0, body) / range.bodygroup_base) % range.bodygroup_count : 0;
        return range.bodygroup_model == index;
    };

    // The DX12 target is single-sampled. Source can only draw a whole studio model,
    // so keep its color pass intact when a selected mesh needs MSAA alpha-to-coverage.
    static ConVarRef alpha_coverage("mat_alphacoverage", true);
    if (!prop && lighting_origin && alpha_coverage.IsValid() && alpha_coverage.GetBool()
        && g_pMaterialSystem->GetCurrentConfigForVideoCard().m_nAASamples > 1
        && std::any_of(cached_instances.begin(), cached_instances.end(), [&](ModelMeshRange const& range)
        {
            Material const& material = io_scene.materials[range.instance.material_index];
            return material.alpha_test && material.blend == Material::kOpaque && selected(range);
        }))
    {
        if (io_scene.shadowmap_textures.empty())
            return false;
        lighting_origin = nullptr;
    }

    uint32_t transform_index = io_scene.transforms.Append(MakeSceneTransform(model_to_world)).offset;
    // A VHV mesh is a VTX strip group, ordered by body, model, LOD and mesh.
    // Filter the directory by LOD before selecting the active bodygroup.
    std::vector<HardwareVerts::MeshHeader_t> groups;
    CUtlBuffer vhv(0, 0, CUtlBuffer::READ_ONLY);
    // CModelRender::DrawModel: a static prop that uses bump mapping (a $bumpmap or $phong material)
    // ignores its baked color mesh and is lit from the lighting cache like a dynamic model.
    if (prop && !(prop->flags & STATIC_PROP_NO_PER_VERTEX_LIGHTING) && !cached_instances.front().uses_bumpmapping)
    {
        bool hdr = g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE;
        char filename[64];
        V_snprintf(filename, sizeof(filename), hdr ? "sp_hdr_%d.vhv" : "sp_%d.vhv", prop->index);
        if (g_pFullFileSystem->ReadFile(filename, "GAME", vhv))
            ReadColorGroups(vhv, cached_instances.front().checksum, cached_instances.front().lod, groups);
    }
    if (!groups.empty())
    {
        size_t index = 0;
        bool matches = std::all_of(cached_instances.begin(), cached_instances.end(), [&](ModelMeshRange const& range)
        {
            for (auto count : range.group_sizes)
                if (index >= groups.size() || groups[index++].m_nVertexes != count)
                    return false;
            return true;
        });
        if (matches && index == groups.size())
            ++io_scene.vhv_count;
        else
            groups.clear();
    }
    size_t group_index = 0;
    // Static props get their lighting block on first visibility. Until then the
    // shadow shader only needs to recognize an ambient-lit model by its offset.
    uint32_t ambient_cube_offset = RenderInstance::kInvalidAmbientCubeOffset;
    if (lighting_origin && (!prop || groups.empty()))
        ambient_cube_offset = prop ? 0u : AppendAmbientCube(*lighting_origin, cached_instances.front().ambient_boost, io_scene);

    bool appended = false;
    for (ModelMeshRange const& range : cached_instances)
    {
        size_t first_group = group_index;
        group_index += range.group_sizes.size();
        if (!selected(range))
            continue;

        RenderInstance const& cached_instance = range.instance;
        RenderInstance instance = cached_instance;
        instance.transform_index = transform_index;
        instance.bone_offset = bone_offset;
        instance.bone_count = bone_count;
        if (pose && pose->eyeball_offset != RenderInstance::kNoEyeball && range.eyeball != RenderInstance::kNoEyeball)
            instance.eyeball = pose->eyeball_offset + range.eyeball;
        if (pose && pose->flex_weights && range.flex)
            instance.vertex_offset = FlexVertices(range, *pose, io_scene);
        if (prop && !groups.empty())
        {
            instance.use_coverage = 1;
            instance.static_color_offset = io_scene.static_colors.Size();
            for (size_t j = 0; j < range.group_sizes.size(); ++j)
            {
                uint32_t count = range.group_sizes[j];
                auto* bytes = static_cast<unsigned char const*>(vhv.Base()) + groups[first_group + j].m_nOffset;
                for (uint32_t i = 0; i < count; ++i)
                {
                    uint32_t bgra;
                    std::memcpy(&bgra, bytes + i * sizeof(bgra), sizeof(bgra));
                    io_scene.static_colors.Append(bgra);
                }
            }
        }
        instance.is_visible = lighting_origin ? RenderInstance::kVisible : RenderInstance::kShadowOnly;
        instance.ambient_cube_offset = ambient_cube_offset;
        if (modulation)
            std::copy_n(modulation, 3, instance.color);
        io_scene.instances.Append(instance);
        appended = true;
    }

    return appended && lighting_origin != nullptr;
}

void SourceModelManager::Reset()
{
    material_indices_.clear();
    model_instances_by_key_.clear();
    vertex_frame_ = -1;
    flexed_first_ = flexed_end_ = 0;
    flexed_offsets_.clear();
}

std::shared_ptr<SourceModelManager::MeshFlex const> SourceModelManager::LoadMeshFlex(studiohdr_t const& studio_hdr,
    mstudiomesh_t const& mesh, std::vector<int> const& mesh_indices_of_vertices)
{
    auto flex = std::make_shared<MeshFlex>();
    flex->vertex_count = static_cast<uint32_t>(mesh_indices_of_vertices.size());
    flex->first_hardware.assign(static_cast<size_t>((std::max)(mesh.numvertices, 0)) + 1, 0);
    for (int index : mesh_indices_of_vertices)
        ++flex->first_hardware[index + 1];
    for (size_t i = 1; i < flex->first_hardware.size(); ++i)
        flex->first_hardware[i] += flex->first_hardware[i - 1];
    flex->hardware.resize(mesh_indices_of_vertices.size());
    std::vector<uint32_t> cursor(flex->first_hardware.begin(), flex->first_hardware.end() - 1);
    for (uint32_t i = 0; i < mesh_indices_of_vertices.size(); ++i)
        flex->hardware[cursor[mesh_indices_of_vertices[i]]++] = i;

    // studiorender converts the float16 deltas to fixed point in place once it loads the model.
    bool const fixed = (studio_hdr.flags & STUDIOHDR_FLAGS_FLEXES_CONVERTED) != 0;
    float const scale = studio_hdr.VertAnimFixedPointScale();
    for (int flex_index = 0; flex_index < mesh.numflexes; ++flex_index)
    {
        mstudioflex_t* source = mesh.pFlex(flex_index);
        MeshFlex::Flex entry = {source->flexdesc, source->flexpair,
            {source->target0, source->target1, source->target2, source->target3},
            static_cast<uint32_t>(flex->deltas.size()), 0};
        int const stride = source->VertAnimSizeBytes();
        for (int i = 0; i < source->numverts; ++i)
        {
            auto* vertanim = reinterpret_cast<mstudiovertanim_t*>(source->pBaseVertanim() + i * stride);
            if (vertanim->index >= mesh.numvertices)
                continue;
            Vector const position = fixed ? vertanim->GetDeltaFixed(scale) : vertanim->GetDeltaFloat();
            Vector const normal = fixed ? vertanim->GetNDeltaFixed(scale) : vertanim->GetNDeltaFloat();
            flex->deltas.push_back({vertanim->index, vertanim->speed, vertanim->side,
                {position.x, position.y, position.z}, {normal.x, normal.y, normal.z}});
        }
        entry.count = static_cast<uint32_t>(flex->deltas.size()) - entry.first;
        if (entry.count)
            flex->flexes.push_back(entry);
    }
    return flex;
}

void SourceModelManager::BeginFrameVertices(RenderScene& io_scene)
{
    if (vertex_frame_ == gpGlobals->framecount)
        return;
    vertex_frame_ = gpGlobals->framecount;
    flexed_offsets_.clear();
    // A model loaded after the flexed vertices keeps them resident until the next level.
    if (flexed_end_ && io_scene.vertices.Size() == flexed_end_)
        io_scene.vertices.Truncate(flexed_first_);
    flexed_first_ = flexed_end_ = 0;
}

namespace
{
// The weight of a flex at a flexdesc value: a trapezoid that rises from target0 to target1,
// holds 1 to target2 and falls to 0 at target3.
float RampFlexWeight(float const (&target)[4], float value)
{
    if (value <= target[0] || value >= target[3])
        return 0.0f;
    if (value < target[1])
        return (value - target[0]) / (target[1] - target[0]);
    if (value > target[2])
        return (target[3] - value) / (target[3] - target[2]);
    return 1.0f;
}
}

uint32_t SourceModelManager::FlexVertices(ModelMeshRange const& range, StudioModelPose const& pose, RenderScene& io_scene)
{
    MeshFlex const& flex = *range.flex;
    uint32_t const resident = range.instance.vertex_offset;
    auto const key = std::make_pair(pose.key, &flex);
    if (pose.key)
    {
        auto it = flexed_offsets_.find(key);
        if (it != flexed_offsets_.end())
            return it->second;
    }

    bool active = false;
    for (MeshFlex::Flex const& entry : flex.flexes)
    {
        auto weight = [&](float const* weights, int desc)
        {
            return weights && desc >= 0 && desc < pose.flex_count ? RampFlexWeight(entry.target, weights[desc]) : 0.0f;
        };
        float const* delayed = pose.flex_delayed_weights ? pose.flex_delayed_weights : pose.flex_weights;
        float const right = weight(pose.flex_weights, entry.flexdesc);
        float const right_delayed = weight(delayed, entry.flexdesc);
        float const left = entry.flexpair ? weight(pose.flex_weights, entry.flexpair) : right;
        float const left_delayed = entry.flexpair ? weight(delayed, entry.flexpair) : right_delayed;
        if (right == 0.0f && right_delayed == 0.0f && left == 0.0f && left_delayed == 0.0f)
            continue;
        if (!active)
        {
            Vertex const* base = io_scene.vertices.At(resident);
            flex_scratch_.assign(base, base + flex.vertex_count);
            active = true;
        }
        for (uint32_t i = entry.first; i < entry.first + entry.count; ++i)
        {
            MeshFlex::Delta const& delta = flex.deltas[i];
            float const side = delta.side * (1.0f / 255.0f);
            float const speed = delta.speed * (1.0f / 255.0f);
            float const w = (right + (left - right) * side) * speed
                + (right_delayed + (left_delayed - right_delayed) * side) * (1.0f - speed);
            if (w == 0.0f)
                continue;
            for (uint32_t j = flex.first_hardware[delta.index]; j < flex.first_hardware[delta.index + 1]; ++j)
            {
                Vertex& vertex = flex_scratch_[flex.hardware[j]];
                for (int k = 0; k < 3; ++k)
                {
                    vertex.pos[k] += delta.position[k] * w;
                    vertex.normal[k] += delta.normal[k] * w;
                }
            }
        }
    }
    uint32_t offset = resident;
    if (active)
    {
        if (io_scene.vertices.Size() != flexed_end_)
            flexed_first_ = io_scene.vertices.Size();
        offset = io_scene.vertices.Append(flex_scratch_).offset;
        flexed_end_ = io_scene.vertices.Size();
    }
    if (pose.key)
        flexed_offsets_.emplace(key, offset);
    return offset;
}

bool SourceModelManager::AppendLoadedModelGeometry(char const* model_name, int skin, RenderScene& io_scene,
    gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager, std::vector<ModelMeshRange>& out_cached_instances)
{
    if (!model_name || model_name[0] == '\0' || !mdlcache || !g_pStudioRender)
    {
        return false;
    }

    MDLHandle_t mdl_handle = mdlcache->FindMDL(model_name);
    if (mdl_handle == MDLHANDLE_INVALID)
    {
        return false;
    }

    MDLCACHE_CRITICAL_SECTION();
    studiohdr_t* studio_hdr = mdlcache->LockStudioHdr(mdl_handle);
    if (!studio_hdr)
    {
        return false;
    }

    studiohwdata_t* hardware_data = mdlcache->GetHardwareData(mdl_handle);
    if (!hardware_data)
    {
        mdlcache->UnlockStudioHdr(mdl_handle);
        return false;
    }

    vertexFileHeader_t* vertex_data = mdlcache->GetVertexData(mdl_handle);
    if (!vertex_data || hardware_data->m_NumLODs <= 0 || !hardware_data->m_pLODs)
    {
        mdlcache->UnlockStudioHdr(mdl_handle);
        return false;
    }

    int lod_index = (std::max)(0, (std::min)(hardware_data->m_RootLOD, hardware_data->m_NumLODs - 1));
    studioloddata_t& lod_data = hardware_data->m_pLODs[lod_index];
    int global_mesh_index = 0;
    uint32_t first_eyeball = 0;
    out_cached_instances.clear();
    for (int body_part_index = 0; body_part_index < studio_hdr->numbodyparts; ++body_part_index)
    {
        mstudiobodyparts_t* body_part = studio_hdr->pBodypart(body_part_index);
        for (int model_index = 0; model_index < body_part->nummodels; ++model_index)
        {
            mstudiomodel_t* model = body_part->pModel(model_index);
            uint32_t const model_first_eyeball = first_eyeball;
            first_eyeball += static_cast<uint32_t>((std::max)(model->numeyeballs, 0));
            for (int mesh_index = 0; mesh_index < model->nummeshes; ++mesh_index, ++global_mesh_index)
            {
                if (global_mesh_index >= hardware_data->m_NumStudioMeshes)
                {
                    break;
                }

                mstudiomesh_t* mesh = model->pMesh(mesh_index);
                model->vertexdata.pVertexData = vertex_data->GetVertexData();
                model->vertexdata.pTangentData = vertex_data->GetTangentData();
                mesh->vertexdata.modelvertexdata = &model->vertexdata;
                mstudio_meshvertexdata_t const* mesh_vertex_data = &mesh->vertexdata;
                if (!mesh_vertex_data->modelvertexdata || !mesh_vertex_data->modelvertexdata->pVertexData)
                {
                    continue;
                }

                studiomeshdata_t& mesh_data = lod_data.m_pMeshData[global_mesh_index];
                if (mesh_data.m_NumGroup <= 0 || !mesh_data.m_pMeshGroup)
                {
                    continue;
                }

                float fallback_lightmap_u = 0.5f / static_cast<float>((std::max)(io_scene.lightmap_atlas.width, 1));
                float fallback_lightmap_v = 0.5f / static_cast<float>((std::max)(io_scene.lightmap_atlas.height, 1));
                std::vector<Vertex> mesh_vertices;
                std::vector<uint32_t> mesh_indices;

                std::vector<uint32_t> group_sizes;
                std::vector<int> mesh_indices_of_vertices; // the mesh vertex of each hardware vertex
                for (int group_index = 0; group_index < mesh_data.m_NumGroup; ++group_index)
                {
                    studiomeshgroup_t const& mesh_group = mesh_data.m_pMeshGroup[group_index];
                    // Keep the original hardware vertex order. The VHV stream has one color per
                    // group vertex, not one per index and not one per unique MDL position.
                    uint32_t first = static_cast<uint32_t>(mesh_vertices.size());
                    group_sizes.push_back(mesh_group.m_NumVertices);
                    for (int i = 0; i < mesh_group.m_NumVertices; ++i)
                    {
                        int index = mesh_group.m_pGroupIndexToMeshIndex[i];
                        if (index >= mesh->numvertices)
                        {
                            mdlcache->UnlockStudioHdr(mdl_handle);
                            return false;
                        }
                        Vertex vertex = MakeStudioMeshVertex(*mesh_vertex_data->Position(index),
                            *mesh_vertex_data->Normal(index), *mesh_vertex_data->Texcoord(index),
                            fallback_lightmap_u, fallback_lightmap_v);
                        if (mesh_vertex_data->HasTangentData())
                        {
                            Vector4D const& tangent = *mesh_vertex_data->TangentS(index);
                            vertex.tangent[0] = tangent.x;
                            vertex.tangent[1] = tangent.y;
                            vertex.tangent[2] = tangent.z;
                            vertex.tangent[3] = tangent.w < 0.0f ? -1.0f : 1.0f;
                        }
                        FillStudioBoneData(*mesh_vertex_data->BoneWeights(index), vertex);
                        mesh_vertices.push_back(vertex);
                        mesh_indices_of_vertices.push_back(index);
                    }
                    for (int strip_index = 0; strip_index < mesh_group.m_NumStrips; ++strip_index)
                    {
                        OptimizedModel::StripHeader_t const& strip = mesh_group.m_pStripData[strip_index];
                        std::vector<uint32_t> strip_vertices;
                        strip_vertices.reserve(strip.numIndices);
                        for (int i = 0; i < strip.numIndices; ++i)
                        {
                            unsigned short index = mesh_group.m_pIndices[strip.indexOffset + i];
                            if (index >= mesh_group.m_NumVertices)
                            {
                                mdlcache->UnlockStudioHdr(mdl_handle);
                                return false;
                            }
                            strip_vertices.push_back(first + index);
                        }
                        bool is_triangle_strip = (strip.flags & OptimizedModel::STRIP_IS_TRISTRIP) != 0;
                        AppendStripAsTriangleList(mesh_indices, strip_vertices, is_triangle_strip);
                    }
                }

                if (mesh_vertices.empty() || mesh_indices.empty())
                {
                    continue;
                }

                std::shared_ptr<MeshFlex const> flex = mesh->numflexes > 0
                    ? LoadMeshFlex(*studio_hdr, *mesh, mesh_indices_of_vertices) : nullptr;
                uint32_t material_index = ResolveMaterialIndex(*studio_hdr, lod_data, *mesh, skin, io_scene, device,
                    cmd_buffer, image_layouts, texture_manager, material_manager, material_indices_);
                MirroredBuffer<Vertex>::Slice vertex_slice = io_scene.vertices.Append(mesh_vertices);
                MirroredBuffer<uint32_t>::Slice index_slice = io_scene.indices.Append(mesh_indices);
                RenderInstance instance = {};
                instance.vertex_offset = vertex_slice.offset;
                instance.index_offset = index_slice.offset;
                instance.index_count = index_slice.count;
                instance.material_index = material_index;
                instance.transform_index = 0;
                instance.bone_offset = RenderInstance::kInvalidBoneOffset;
                instance.bone_count = 0;
                instance.is_visible = RenderInstance::kVisible;
                out_cached_instances.push_back({instance, body_part->base, body_part->nummodels, model_index,
                    static_cast<uint32_t>(studio_hdr->checksum), static_cast<uint32_t>(lod_index), std::move(group_sizes),
                    (studio_hdr->flags & STUDIOHDR_FLAGS_AMBIENT_BOOST) != 0,
                    (studio_hdr->flags & STUDIOHDR_FLAGS_USES_BUMPMAPPING) != 0,
                    mesh->materialtype == 1 && mesh->materialparam >= 0 && mesh->materialparam < model->numeyeballs
                        ? model_first_eyeball + static_cast<uint32_t>(mesh->materialparam) : RenderInstance::kNoEyeball,
                    std::move(flex)});
            }
        }
    }

    mdlcache->UnlockStudioHdr(mdl_handle);
    return !out_cached_instances.empty();
}

void SourceModelManager::PreloadPrecachedModels(RenderScene& io_scene, gpu::DevicePtr const& device,
    gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager)
{
    double const start = Plat_FloatTime();
    int loaded = 0;
    for (int index = 1; index < MAX_MODELS; ++index)
    {
        model_t const* model = modelinfo->GetModel(index);
        if (!model || modelinfo->GetModelType(model) != mod_studio)
            continue;
        char const* model_name = modelinfo->GetModelName(model);
        std::string model_key = BuildModelCacheKey(model_name, 0);
        if (model_instances_by_key_.count(model_key))
            continue;
        std::vector<ModelMeshRange> cached_instances;
        if (!AppendLoadedModelGeometry(model_name, 0, io_scene, device, cmd_buffer, image_layouts,
                texture_manager, material_manager, cached_instances))
            continue;
        model_instances_by_key_.emplace(std::move(model_key), std::move(cached_instances));
        ++loaded;
    }
    DevMsg("RenderNext: preloaded %d precached models in %.2f s.\n", loaded, Plat_FloatTime() - start);
}

bool SourceModelManager::LoadModel(char const* model_name, int skin, int body, matrix3x4_t const& model_to_world,
    Vector const* lighting_origin, RenderScene& io_scene, uint32_t bone_offset, uint32_t bone_count,
    gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager, float const* modulation, StaticPropInstance const* prop,
    StudioModelPose const* pose)
{
    std::string model_key = BuildModelCacheKey(model_name, skin);
    auto existing_instance = model_instances_by_key_.find(model_key);
    if (existing_instance != model_instances_by_key_.end())
    {
        return AppendInstanceRanges(existing_instance->second, body, model_to_world, lighting_origin,
            bone_offset, bone_count, io_scene, modulation, prop, pose);
    }

    std::vector<ModelMeshRange> cached_instances;
    double const load_start = frame_timing::Enabled() ? Plat_FloatTime() : 0;
    bool const loaded = AppendLoadedModelGeometry(model_name, skin, io_scene, device, cmd_buffer, image_layouts,
        texture_manager, material_manager, cached_instances);
    if (load_start > 0)
    {
        frame_timing::Add("ModelLoad", Plat_FloatTime() - load_start);
        Msg("RenderNext: loaded %s (skin %d) in %.1f ms\n", model_name, skin, (Plat_FloatTime() - load_start) * 1000);
    }
    if (!loaded)
        return false;

    auto it = model_instances_by_key_.emplace(std::move(model_key), std::move(cached_instances)).first;

    return AppendInstanceRanges(it->second, body, model_to_world, lighting_origin,
        bone_offset, bone_count, io_scene, modulation, prop, pose);
}
