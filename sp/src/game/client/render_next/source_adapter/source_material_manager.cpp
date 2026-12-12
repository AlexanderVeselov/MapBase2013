#include "cbase.h"
#include "source_material_manager.h"

#include "../render_scene.h"

#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "texture_group_names.h"

#include <algorithm>

extern IMaterialSystem* materials;

namespace
{
std::string StripExtension(std::string path)
{
    size_t extension_pos = path.find_last_of('.');
    if (extension_pos != std::string::npos)
    {
        path.erase(extension_pos);
    }
    return path;
}

IMaterial* FindNamedMaterial(char const* material_name)
{
    if (!material_name || material_name[0] == '\0')
    {
        return nullptr;
    }

    IMaterial* material = materials->FindMaterial(material_name, TEXTURE_GROUP_WORLD, false);
    if (material && !IsErrorMaterial(material))
    {
        return material;
    }

    material = materials->FindMaterial(material_name, TEXTURE_GROUP_MODEL, false);
    if (material && !IsErrorMaterial(material))
    {
        return material;
    }

    return nullptr;
}

IMaterialVar* DefinedMaterialVar(IMaterial* material, char const* name)
{
    if (!material)
        return nullptr;
    bool found = false;
    IMaterialVar* value = material->FindVar(name, &found, false);
    return found && value && value->IsDefined() ? value : nullptr;
}

bool ResolveTextureName(IMaterial* material, char const* name, std::string& out_texture_name)
{
    IMaterialVar* base_texture_var = DefinedMaterialVar(material, name);
    if (!base_texture_var)
        return false;

    ITexture* texture = base_texture_var->IsTexture() ? base_texture_var->GetTextureValue() : nullptr;
    if (texture && !texture->IsError())
    {
        out_texture_name = StripExtension(texture->GetName());
        std::replace(out_texture_name.begin(), out_texture_name.end(), '\\', '/');
        return !out_texture_name.empty();
    }

    char const* base_texture_name = base_texture_var->GetType() == MATERIAL_VAR_TYPE_STRING
        ? base_texture_var->GetStringValue() : nullptr;
    if (!base_texture_name || base_texture_name[0] == '\0')
    {
        return false;
    }

    out_texture_name = StripExtension(base_texture_name);
    std::replace(out_texture_name.begin(), out_texture_name.end(), '\\', '/');
    return !out_texture_name.empty();
}

void ReadTextureTransform(IMaterial* material, char const* name, float (&rows)[2][4], float scale = 1.0f)
{
    IMaterialVar* value = DefinedMaterialVar(material, name);
    if (value && value->GetType() == MATERIAL_VAR_TYPE_MATRIX)
    {
        VMatrix const& matrix = value->GetMatrixValue();
        for (int row = 0; row < 2; ++row)
            for (int col = 0; col < 4; ++col)
                rows[row][col] = matrix[row][col];
    }

    for (auto& row : rows)
        for (float& component : row)
            component *= scale;
}

void ReadMaterialTint(IMaterial* material, char const* name, float (&tint)[3])
{
    if (auto* value = DefinedMaterialVar(material, name); value && value->GetType() == MATERIAL_VAR_TYPE_VECTOR)
        value->GetVecValue(tint, 3);
}

void ResolveMaterialAlphaTestState(IMaterial* material, Material& out_material)
{
    if (!material)
    {
        return;
    }

    if (!material->IsAlphaTested() && !material->GetMaterialVarFlag(MATERIAL_VAR_ALPHATEST))
    {
        return;
    }

    out_material.alpha_test = 1;

    bool found = false;
    IMaterialVar* alpha_test_reference_var = material->FindVar("$alphatestreference", &found, false);
    if (found && alpha_test_reference_var && alpha_test_reference_var->GetFloatValue() > 0.0f)
    {
        out_material.alpha_test_reference = alpha_test_reference_var->GetFloatValue();
    }
}

void ResolveMaterialProperties(IMaterial* material, Material& out_material)
{
    if (!material)
    {
        return;
    }

    char const* shader = material->GetShaderName();
    if (shader && (!Q_stricmp(shader, "Water") || !Q_stricmp(shader, "SDK_Water")
        || !Q_stricmp(shader, "Water_DX90") || !Q_stricmp(shader, "SDK_Water_DX90")))
        out_material.flags |= Material::kWater;
    if (shader && (!Q_stricmp(shader, "UnlitGeneric") || !Q_stricmp(shader, "SDK_UnlitGeneric")))
        out_material.flags |= Material::kUnlit;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_SELFILLUM))
        out_material.flags |= Material::kSelfIllum;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_NOFOG))
        out_material.flags |= Material::kNoFog;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_BASEALPHAENVMAPMASK))
        out_material.flags |= Material::kEnvBaseAlpha;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_NORMALMAPALPHAENVMAPMASK))
        out_material.flags |= Material::kEnvNormalAlpha;
    if (auto* value = DefinedMaterialVar(material, "$ssbump"); value && value->GetIntValue())
        out_material.flags |= Material::kSsBump;
    if (auto* value = DefinedMaterialVar(material, "$nodiffusebumplighting"); value && value->GetIntValue())
        out_material.flags |= Material::kNoDiffuseBump;
    if (auto* value = DefinedMaterialVar(material, "$phong"); value && value->GetIntValue())
        out_material.flags |= Material::kPhong;
    if (auto* value = DefinedMaterialVar(material, "$basemapalphaphongmask"); value && value->GetIntValue())
        out_material.flags |= Material::kPhongBaseAlpha;
    if (auto* value = DefinedMaterialVar(material, "$invertphongmask"); value && value->GetIntValue())
        out_material.flags |= Material::kInvertPhongMask;

    if (material->GetMaterialVarFlag(MATERIAL_VAR_ADDITIVE))
        out_material.blend = Material::kAdditive;
    else if (material->GetMaterialVarFlag(MATERIAL_VAR_TRANSLUCENT) || (!out_material.alpha_test && material->IsTranslucent()))
        out_material.blend = Material::kTranslucent;

    bool found = false;
    IMaterialVar* alpha = material->FindVar("$alpha", &found, false);
    if (found && alpha && alpha->IsDefined())
        out_material.opacity = alpha->GetFloatValue();

    ReadMaterialTint(material, "$color", out_material.tint);
    ReadMaterialTint(material, "$detailtint", out_material.detail_tint);
    ReadMaterialTint(material, "$selfillumtint", out_material.selfillum_tint);
    ReadMaterialTint(material, "$envmaptint", out_material.envmap_tint);
    ReadMaterialTint(material, "$phongtint", out_material.phong_tint);
    ReadMaterialTint(material, "$phongfresnelranges", out_material.phong_fresnel);
    if (auto* value = DefinedMaterialVar(material, "$phongexponent"))
        out_material.phong_exponent = value->GetFloatValue();
    if (auto* value = DefinedMaterialVar(material, "$phongboost"))
        out_material.phong_boost = value->GetFloatValue();
    if (auto* value = DefinedMaterialVar(material, "$detailblendmode"))
        out_material.detail_mode = static_cast<uint32_t>(value->GetIntValue());
    if (auto* value = DefinedMaterialVar(material, "$detailblendfactor"))
        out_material.detail_factor = value->GetFloatValue();
    if (auto* value = DefinedMaterialVar(material, "$envmapcontrast"))
        out_material.envmap_contrast = value->GetFloatValue();
    if (auto* value = DefinedMaterialVar(material, "$envmapsaturation"))
        out_material.envmap_saturation = value->GetFloatValue();
    if (auto* value = DefinedMaterialVar(material, "$fresnelreflection"))
        out_material.fresnel_reflection = value->GetFloatValue();
    if (auto* enabled = DefinedMaterialVar(material, "$envmapparallax"); enabled && enabled->GetIntValue())
    {
        char const* bounds_names[] = {"$envmapparallaxobb1", "$envmapparallaxobb2", "$envmapparallaxobb3"};
        bool have_bounds = true;
        for (int row = 0; row < 3; ++row)
        {
            auto* bounds = DefinedMaterialVar(material, bounds_names[row]);
            if (bounds && bounds->GetType() == MATERIAL_VAR_TYPE_VECTOR && bounds->VectorSize() >= 4)
                bounds->GetVecValue(out_material.envmap_bounds[row], 4);
            else
                have_bounds = false;
        }
        if (have_bounds)
        {
            out_material.flags |= Material::kEnvParallax;
            ReadMaterialTint(material, "$envmaporigin", out_material.envmap_origin);
        }
    }

    auto* detail_scale = DefinedMaterialVar(material, "$detailscale");
    ReadTextureTransform(material, "$basetexturetransform", out_material.base_transform);
    ReadTextureTransform(material, "$basetexturetransform2", out_material.base2_transform);
    ReadTextureTransform(material, "$detailtexturetransform", out_material.detail_transform,
        detail_scale ? detail_scale->GetFloatValue() : 4.0f);
    ReadTextureTransform(material, "$bumptransform", out_material.bump_transform);
    ReadTextureTransform(material, "$bumptransform2", out_material.bump2_transform);
    if (auto* value = DefinedMaterialVar(material, "$bumptransform2"); !value)
        ReadTextureTransform(material, "$bumptransform", out_material.bump2_transform);
    ReadTextureTransform(material, "$blendmasktransform", out_material.blend_mask_transform);
    ReadTextureTransform(material, "$envmapmasktransform", out_material.envmap_mask_transform);
}
}

void SourceMaterialManager::Reset()
{
    material_ids_by_name_.clear();
}

void SourceMaterialManager::EnsureFallbackMaterial(RenderScene& scene)
{
    if (!scene.materials.Empty())
    {
        return;
    }

    scene.materials.Append(Material{0});
}

uint32_t SourceMaterialManager::LoadMaterial(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
    SourceTextureManager& texture_manager, char const* material_name)
{
    EnsureFallbackMaterial(scene);

    if (!material_name || material_name[0] == '\0')
    {
        return 0;
    }

    auto existing = material_ids_by_name_.find(material_name);
    if (existing != material_ids_by_name_.end())
    {
        return existing->second;
    }

    Material material = {};
    IMaterial* source_material = FindNamedMaterial(material_name);
    ResolveMaterialAlphaTestState(source_material, material);
    ResolveMaterialProperties(source_material, material);
    auto load_texture = [&](char const* parameter, bool cubemap = false)
    {
        std::string name;
        return ResolveTextureName(source_material, parameter, name)
            ? texture_manager.LoadTexture(device, cmd_buffer, image_layouts, name.c_str(), cubemap) : 0u;
    };
    material.albedo_texture_id = load_texture("$basetexture");
    material.albedo2_texture_id = load_texture("$basetexture2");
    material.detail_texture_id = load_texture("$detail");
    material.bump_texture_id = load_texture("$bumpmap");
    material.bump2_texture_id = load_texture("$bumpmap2");
    material.blend_mask_id = load_texture("$blendmodulatetexture");
    material.selfillum_mask_id = load_texture("$selfillummask");
    material.envmap_id = load_texture("$envmap", true);
    material.envmap_mask_id = load_texture("$envmapmask");
    if (material.flags & Material::kPhong)
        material.phong_exponent_id = load_texture("$phongexponenttexture");

    uint32_t material_id = scene.materials.Append(material).offset;
    material_ids_by_name_.emplace(material_name, material_id);
    return material_id;
}
