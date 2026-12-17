#include "cbase.h"
#include "source_adapter.h"
#include "../core/render_scene.h"
#include "materials/source_material_manager.h"

#include "bsp/bsp_loader.h"
#include "source_occlusion_query.h"
#include "lighting/source_static_prop_lighting.h"
#include "bspfile.h"
#include "engine/ivmodelinfo.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "movevars_shared.h"
#include "shaderapi/ishaderapi.h"
#include "texture_group_names.h"
#include "tier2/tier2.h"

#include <algorithm>
#include <array>
#include <string>

extern IMaterialSystem* materials;

namespace
{
constexpr std::array<char const*, 6> kSkyFaceSuffixes = {"rt", "lf", "bk", "ft", "up", "dn"};

std::string StripExtension(std::string path)
{
    size_t extension_pos = path.find_last_of('.');
    if (extension_pos != std::string::npos && !Q_stricmp(path.c_str() + extension_pos, ".vtf"))
    {
        path.erase(extension_pos);
    }
    return path;
}

bool TryResolveMaterialTexture(IMaterial* material, char const* var_name, std::string& out_texture_name)
{
    if (!material || !var_name)
    {
        return false;
    }

    bool found = false;
    IMaterialVar* texture_var = material->FindVar(var_name, &found, false);
    if (!found || !texture_var)
    {
        return false;
    }

    ITexture* texture = texture_var->IsTexture() ? texture_var->GetTextureValue() : nullptr;
    if (texture && !texture->IsError())
    {
        out_texture_name = StripExtension(texture->GetName());
        std::replace(out_texture_name.begin(), out_texture_name.end(), '\\', '/');
        return !out_texture_name.empty();
    }

    if (texture_var->GetType() != MATERIAL_VAR_TYPE_STRING)
        return false;
    char const* texture_name = texture_var->GetStringValue();
    if (!texture_name || texture_name[0] == '\0')
    {
        return false;
    }

    out_texture_name = StripExtension(texture_name);
    std::replace(out_texture_name.begin(), out_texture_name.end(), '\\', '/');
    return !out_texture_name.empty();
}

SkyFaceSource ResolveSkyFace(char const* material_name)
{
    SkyFaceSource face;
    face.name = material_name;
    IMaterial* material = materials->FindMaterial(material_name, TEXTURE_GROUP_SKYBOX, false);
    if (!material || IsErrorMaterial(material))
        return face;
    bool found = false;
    auto* transform = material->FindVar("$basetexturetransform", &found, false);
    if (found && transform && transform->GetType() == MATERIAL_VAR_TYPE_MATRIX)
    {
        auto const& m = transform->GetMatrixValue();
        for (int i = 0; i < 2; ++i)
        {
            face.transform[i][0] = m[i][0];
            face.transform[i][1] = m[i][1];
            face.transform[i][2] = m[i][3];
        }
    }
    if (g_pMaterialSystemHardwareConfig && g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE)
    {
        if (TryResolveMaterialTexture(material, "$hdrcompressedtexture", face.name))
        {
            face.usage = SourceTextureManager::Usage::kSkyRGBS;
            return face;
        }
        if (TryResolveMaterialTexture(material, "$hdrbasetexture", face.name))
        {
            face.usage = SourceTextureManager::Usage::kSkyHDR;
            return face;
        }
    }
    TryResolveMaterialTexture(material, "$basetexture", face.name);
    return face;
}
}

void SourceQueryDeleter::operator()(void* handle) const
{
    api->DestroyOcclusionQueryObject(static_cast<ShaderAPIOcclusionQuery_t>(handle));
}

SourceOcclusionQuery CreateSourceOcclusionQuery()
{
    auto factory = Sys_GetFactory("shaderapidx9.dll");
    auto* api = factory ? static_cast<IShaderAPI*>(factory(SHADERAPI_INTERFACE_VERSION, nullptr)) : nullptr;
    if (!api)
        return {};
    return SourceOcclusionQuery(api->CreateOcclusionQueryObject(), SourceQueryDeleter{api});
}

char const* SourceAdapter::GetLevelName() const
{
    return engine ? engine->GetLevelName() : "";
}

char const* SourceAdapter::GetSkyName() const
{
    return sv_skyname.GetString();
}

void SourceAdapter::GetSkyboxFaces(std::array<SkyFaceSource, 6>& out_texture_names) const
{
    out_texture_names.fill({});

    std::string sky_name = GetSkyName();
    if (sky_name.empty())
    {
        return;
    }

    for (size_t face_index = 0; face_index < out_texture_names.size(); ++face_index)
    {
        out_texture_names[face_index] = ResolveSkyFace(("skybox/" + sky_name + kSkyFaceSuffixes[face_index]).c_str());
    }
}

void SourceAdapter::LoadSkybox(RenderScene& scene, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager) const
{
    std::array<SkyFaceSource, 6> faces;
    GetSkyboxFaces(faces);
    scene.EnsureFallbackTextures(device, cmd_buffer, image_layouts);
    for (size_t i = 0; i < faces.size(); ++i)
    {
        SkyFaceSource const& source = faces[i];
        auto& face = scene.sky_faces[i];
        face.texture = texture_manager.LoadTexture(device, cmd_buffer, image_layouts,
            source.name.c_str(), source.usage) & 0xffffu;
        std::copy_n(source.transform[0], 3, face.u);
        std::copy_n(source.transform[1], 3, face.v);
    }
}

void SourceAdapter::UnloadWorld()
{
    build_cache_ = {};
    model_manager_.Reset();
    decal_manager_ = {};
    detail_props_.Unload();
    renderable_entity_adapter_ = {};
    ResetStaticPropLightingWorld();
}

void SourceAdapter::BuildWorldScene(char const* level_name, RenderScene& out_scene, gpu::DevicePtr const& device,
    gpu::CommandBuffer& cmd_buffer, std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts,
    SourceTextureManager& texture_manager, SourceMaterialManager& material_manager)
{
    char const* resolved_level_name = (level_name && level_name[0]) ? level_name : GetLevelName();
    out_scene.Reset();
    build_cache_ = {};
    model_manager_.Reset();
    out_scene.transforms.Append(MakeIdentitySceneTransform());
    BspDecalData decal_data;
    LoadBsp(resolved_level_name, out_scene, device, cmd_buffer, image_layouts, texture_manager, material_manager,
        out_scene.lightmap_atlas, build_cache_.brush_model_ranges, build_cache_.pending_props, decal_data);
    decal_manager_.BuildWorld(std::move(decal_data), out_scene, device, cmd_buffer, image_layouts, texture_manager,
        material_manager);
    light_adapter_.LoadWorldLights(resolved_level_name, out_scene);
    detail_props_.Load(out_scene, device, cmd_buffer, image_layouts, texture_manager, material_manager);
    model_manager_.PreloadPrecachedModels(out_scene, device, cmd_buffer, image_layouts, texture_manager,
        material_manager);
    out_scene.world_instance_count = out_scene.instances.Size();
    for (auto const& light : out_scene.lightmap_atlas.local_sources)
        out_scene.local_ids.emplace(std::make_tuple(light.origin.x, light.origin.y, light.origin.z, int(light.type)), light.id);

    // Source animates standard light styles even on maps with no lights using them.
    // Only the styles of BSP world lights can affect the cached prop lighting.
    std::array<bool, MAX_LIGHTSTYLES> used_styles = {};
    auto const& lights = GetSourceWorldLights();
    for (auto const& light : lights)
        if (light.style >= 0 && light.style < MAX_LIGHTSTYLES)
            used_styles[light.style] = true;
    for (int i = 0; i < MAX_LIGHTSTYLES; ++i)
        if (used_styles[i] || lights.empty())
            build_cache_.prop_light_styles.push_back(i);

    build_cache_.static_transform_count = out_scene.transforms.Size();
    out_scene.prev_transforms.Append(out_scene.transforms.Data(), out_scene.transforms.Data() + out_scene.transforms.Size());
    out_scene.static_instance_count = out_scene.world_instance_count;
}

void SourceAdapter::UpdateRenderableEntities(RenderScene& scene, CClientRenderablesList const* renderables,
    bool view_models, gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, SourceTextureManager& texture_manager,
    SourceMaterialManager& material_manager)
{
    if (!device)
    {
        return;
    }

    renderable_entity_adapter_.UpdateRenderableEntities(scene, renderables, view_models, build_cache_, model_manager_, device,
        cmd_buffer, image_layouts, texture_manager, material_manager);
    decal_manager_.Update(scene, device, cmd_buffer, image_layouts, texture_manager, material_manager);
}
