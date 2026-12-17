#include "cbase.h"
#include "source_material_manager.h"

#include "../../core/render_scene.h"

#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "vtf/vtf.h"
#include "texture_group_names.h"

#include <algorithm>
#include <cstring>

extern IMaterialSystem* materials;

namespace
{
std::string StripExtension(std::string path)
{
    size_t extension_pos = path.find_last_of('.');
    if (extension_pos != std::string::npos && !Q_stricmp(path.c_str() + extension_pos, ".vtf"))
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

void ReadTextureTransform(IMaterial* material, char const* name, float (&rows)[2][4])
{
    IMaterialVar* value = DefinedMaterialVar(material, name);
    if (value && value->GetType() == MATERIAL_VAR_TYPE_MATRIX)
    {
        VMatrix const& matrix = value->GetMatrixValue();
        for (int row = 0; row < 2; ++row)
            for (int col = 0; col < 4; ++col)
                rows[row][col] = matrix[row][col];
    }
}

// CBaseVSShader::SetVertexShaderTextureScaledTransform: $detailscale may be a float or a 2D vector.
void ApplyTextureScale(IMaterialVar* scale_var, float (&rows)[2][4], float default_scale)
{
    float scale[2] = {default_scale, default_scale};
    if (scale_var && scale_var->GetType() == MATERIAL_VAR_TYPE_VECTOR)
        scale_var->GetVecValue(scale, 2);
    else if (scale_var)
        scale[0] = scale[1] = scale_var->GetFloatValue();
    rows[0][0] *= scale[0];
    rows[0][1] *= scale[1];
    rows[1][0] *= scale[0];
    rows[1][1] *= scale[1];
    rows[0][3] *= scale[0];
    rows[1][3] *= scale[1];
}

// GammaToLinear as used by the dx9 helpers: values above 1 are treated as already linear.
float SourceGammaToLinear(float value)
{
    return value > 1.0f ? value : powf((std::max)(value, 0.0f), 2.2f);
}

void ReadMaterialTint(IMaterial* material, char const* name, float (&tint)[3])
{
    if (auto* value = DefinedMaterialVar(material, name); value && value->GetType() == MATERIAL_VAR_TYPE_VECTOR)
        value->GetVecValue(tint, 3);
}

// Water, Water_DX90 and the HDR one, Water_DX9_HDR, with or without Mapbase's SDK_ prefix.
bool IsWaterShader(char const* shader)
{
    if (!shader)
        return false;
    if (!Q_strnicmp(shader, "SDK_", 4))
        shader += 4;
    return !Q_stricmp(shader, "Water") || !Q_stricmp(shader, "Water_DX90") || !Q_stricmp(shader, "Water_DX9_HDR");
}

// water.cpp SHADER_DRAW: which of its passes the material draws, and their parameters.
void ResolveWaterProperties(IMaterial* material, Material& out_material)
{
    auto is_texture = [&](char const* name)
    {
        IMaterialVar* var = DefinedMaterialVar(material, name);
        return var && var->IsTexture();
    };
    auto float_value = [&](char const* name, float fallback)
    {
        IMaterialVar* var = DefinedMaterialVar(material, name);
        return var ? var->GetFloatValue() : fallback;
    };
    auto int_value = [&](char const* name)
    {
        IMaterialVar* var = DefinedMaterialVar(material, name);
        return var ? var->GetIntValue() : 0;
    };
    static ConVarRef r_waterforceexpensive("r_waterforceexpensive", true);
    bool const force_cheap = int_value("$forcecheap") != 0;
    bool const force_expensive = !force_cheap
        && ((r_waterforceexpensive.IsValid() && r_waterforceexpensive.GetBool()) || int_value("$forceexpensive") != 0);
    bool const refract = is_texture("$refracttexture");
    bool const reflect = force_expensive && is_texture("$reflecttexture");
    uint32_t flags = 0;
    if (refract)
        flags |= Material::kWaterRefract;
    if (reflect)
        flags |= Material::kWaterReflect;
    if (!force_cheap && (reflect || refract))
        flags |= Material::kWaterExpensive;
    if (!reflect && is_texture("$envmap") && !material->GetMaterialVarFlag(MATERIAL_VAR_DECAL))
        flags |= Material::kWaterCheap | (force_cheap ? 0u : uint32_t(Material::kWaterCheapBlend));
    if (int_value("$nofresnel"))
        flags |= Material::kWaterNoFresnel;
    if (int_value("$blurrefract"))
        flags |= Material::kWaterBlurRefract;
    float scroll[4] = {};
    if (IMaterialVar* var = DefinedMaterialVar(material, "$scroll1"))
        var->GetVecValue(scroll, 2);
    if (IMaterialVar* var = DefinedMaterialVar(material, "$scroll2"))
        var->GetVecValue(scroll + 2, 2);
    if (fabsf(scroll[0]) > 0.0f)
        flags |= Material::kWaterMultitexture;
    for (int i = 0; i < 4; ++i)
        out_material.water_scroll[i] = scroll[i];
    out_material.water_flags = flags;
    ReadMaterialTint(material, "$refracttint", out_material.water_refract_tint);
    ReadMaterialTint(material, "$reflecttint", out_material.water_reflect_tint);
    ReadMaterialTint(material, "$fogcolor", out_material.water_fog_color);
    out_material.water_refract_amount = float_value("$refractamount", 0.0f);
    out_material.water_reflect_amount = float_value("$reflectamount", 0.8f);
    out_material.water_fog_start = float_value("$fogstart", 0.0f);
    out_material.water_fog_end = float_value("$fogend", 0.0f);
    out_material.water_reflect_blend = float_value("$reflectblendfactor", 1.0f);
    out_material.water_cheap_start = float_value("$cheapwaterstartdistance", 500.0f);
    out_material.water_cheap_end = float_value("$cheapwaterenddistance", 1000.0f);
    ReadTextureTransform(material, "$bumptransform", out_material.bump_transform);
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

    if (auto* reference = DefinedMaterialVar(material, "$alphatestreference"))
        out_material.alpha_test_reference = std::clamp(reference->GetFloatValue(), 0.0f, 1.0f);
}

void ResolveMaterialProperties(IMaterial* material, Material& out_material)
{
    if (!material)
    {
        return;
    }

    char const* shader = material->GetShaderName();
    // VertexLitGeneric/UnlitGeneric (and the Phong skin path) share one dx9 helper.
    bool const vertex_lit = shader && (Q_stristr(shader, "VertexLitGeneric") || Q_stristr(shader, "UnlitGeneric"));
    if (IsWaterShader(shader))
        out_material.flags |= Material::kWater;
    if (shader && (!Q_stricmp(shader, "UnlitGeneric") || !Q_stricmp(shader, "SDK_UnlitGeneric")))
        out_material.flags |= Material::kUnlit;
    // UnlitTwoTexture: base * $texture2 * linear modulation, written with alpha 1.
    bool const two_texture = shader && Q_stristr(shader, "UnlitTwoTexture");
    if (two_texture)
    {
        out_material.flags |= Material::kUnlit | Material::kOpaqueAlpha;
        out_material.detail_mode = 8;
        out_material.detail_factor = 1.0f;
    }
    // DecalModulate multiplies the framebuffer by 2 * lerp(0.5, base, alpha).
    if (shader && Q_stristr(shader, "DecalModulate"))
        out_material.flags |= Material::kDecalModulate | Material::kUnlit;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_NOCULL))
        out_material.flags |= Material::kNoCull;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_NO_DEBUG_OVERRIDE))
        out_material.flags |= Material::kNoDebugOverride;
    if (material->GetMaterialVarFlag(MATERIAL_VAR_HALFLAMBERT))
        out_material.flags |= Material::kHalfLambert;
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
    // vertexlitgeneric_dx9_helper.cpp WantsSkinShader: $phong draws through the skin shader only
    // with a $lightwarptexture, $basemapalphaphongmask 1 or a $bumpmap; otherwise it is ignored.
    auto is_texture = [&](char const* name)
    {
        IMaterialVar* var = DefinedMaterialVar(material, name);
        return var && var->IsTexture();
    };
    // Mapbase's game_shader_dx9 replaces the stock shaders with its SDK_ ones; some
    // features exist only there.
    bool const sdk_shader = shader && !Q_strnicmp(shader, "SDK_", 4);
    auto* phong_mask_in_base = DefinedMaterialVar(material, "$basemapalphaphongmask");
    auto* phong_var = DefinedMaterialVar(material, "$phong");
    bool const phong_enabled = phong_var && phong_var->GetIntValue();
    bool const vertex_lit_generic = shader && Q_stristr(shader, "VertexLitGeneric");
    if (vertex_lit_generic && phong_enabled
        && (is_texture("$lightwarptexture") || (phong_mask_in_base && phong_mask_in_base->GetIntValue() == 1)
            || is_texture("$bumpmap")))
    {
        // skin_ps20b always lights its diffuse with half-Lambert; Mapbase's
        // $phongdisablehalflambert turns that off.
        out_material.flags |= Material::kPhong;
        // The skin shader ignores $halflambert.
        auto* disable_half_lambert = DefinedMaterialVar(material, "$phongdisablehalflambert");
        if (!sdk_shader || !disable_half_lambert || !disable_half_lambert->GetIntValue())
            out_material.flags |= Material::kHalfLambert;
        else
            out_material.flags &= ~Material::kHalfLambert;
        // Mapbase's SDK_skin_ps20b also takes the phong mask from a $envmapmask.
        if (sdk_shader && is_texture("$envmapmask"))
            out_material.flags |= Material::kSkinEnvmapMask;
    }
    // The SDK's LightmappedGeneric and WorldVertexTransition draw $phong only in the flashlight
    // pass (DrawLightmappedGenericFlashlight_DX9_Internal); the stock stdshader_dx9 has none.
    // InitParams already cleared $phong for mat_enable_lightmapped_phong 0 and a $envmapmasktransform.
    bool const brush = shader && (Q_stristr(shader, "LightmappedGeneric") || Q_stristr(shader, "WorldVertexTransition"));
    if (sdk_shader && brush && phong_enabled)
        out_material.flags |= Material::kBrushPhong;
    if (auto* value = DefinedMaterialVar(material, "$basemapalphaphongmask"); value && value->GetIntValue())
        out_material.flags |= Material::kPhongBaseAlpha;
    if (auto* value = DefinedMaterialVar(material, "$invertphongmask"); value && value->GetIntValue())
        out_material.flags |= Material::kInvertPhongMask;

    // Studio models draw with AlphaModulate/ColorModulate set to the entity's render alpha and
    // color, which overwrite $alpha and $color: their vars hold whatever the last draw left there
    // (a fading prop's alpha). RenderNext applies the render alpha and color per instance.
    bool const studio_model = material->GetMaterialVarFlag(MATERIAL_VAR_MODEL);
    bool found = false;
    IMaterialVar* alpha = material->FindVar("$alpha", &found, false);
    if (!studio_model && found && alpha && alpha->IsDefined())
        out_material.opacity = alpha->GetFloatValue();

    // CBaseVSShader::EvaluateBlendRequirements: texture alpha blends only without $alphatest, so an
    // alpha-tested $translucent material (e.g. trainstation_column001) draws opaque with depth writes
    // and culling. $alpha below 1 and vertex alpha still blend.
    if (material->GetMaterialVarFlag(MATERIAL_VAR_ADDITIVE))
        out_material.blend = Material::kAdditive;
    else if (out_material.alpha_test
        ? out_material.opacity < 1.0f || material->GetMaterialVarFlag(MATERIAL_VAR_VERTEXALPHA)
        : material->GetMaterialVarFlag(MATERIAL_VAR_TRANSLUCENT) || material->IsTranslucent())
        out_material.blend = Material::kTranslucent;
    if (auto* alpha2 = DefinedMaterialVar(material, "$alpha2"); alpha2 && alpha2->GetFloatValue() > 0.0f)
        out_material.opacity *= alpha2->GetFloatValue();

    if (!studio_model)
        ReadMaterialTint(material, "$color", out_material.tint);
    float color2[3] = {1.0f, 1.0f, 1.0f};
    ReadMaterialTint(material, "$color2", color2);
    for (int i = 0; i < 3; ++i)
        out_material.tint[i] *= color2[i];
    ReadMaterialTint(material, "$detailtint", out_material.detail_tint);
    if (vertex_lit || two_texture)
    {
        // SetModulationPixelShaderDynamicState_LinearColorSpace / SetPixelShaderConstantGammaToLinear.
        out_material.flags |= Material::kLinearModulation;
        for (int i = 0; i < 3; ++i)
        {
            out_material.tint[i] = SourceGammaToLinear(out_material.tint[i]);
            out_material.detail_tint[i] = SourceGammaToLinear(out_material.detail_tint[i]);
        }
    }
    ReadMaterialTint(material, "$selfillumtint", out_material.selfillum_tint);
    bool const skin = (out_material.flags & Material::kPhong) != 0;
    if (auto* tint = DefinedMaterialVar(material, "$envmaptint"); tint && tint->GetType() == MATERIAL_VAR_TYPE_VECTOR)
    {
        // VertexLitGeneric uploads this constant with SetEnvMapTintPixelShaderDynamicStateGammaToLinear;
        // the skin shader uploads it as it is.
        if (vertex_lit && !skin)
            tint->GetLinearVecValue(out_material.envmap_tint, 3);
        else
            tint->GetVecValue(out_material.envmap_tint, 3);
    }
    ReadMaterialTint(material, "$phongfresnelranges", out_material.phong_fresnel);
    if (auto* value = DefinedMaterialVar(material, "$phongboost"))
        out_material.phong_boost = value->GetFloatValue();
    if (skin)
    {
        // skin_dx9_helper DrawSkin_DX9_Internal.
        bool const exponent_texture = is_texture("$phongexponenttexture");
        auto int_var = [&](char const* name) { auto* var = DefinedMaterialVar(material, name); return var ? var->GetIntValue() : 0; };
        bool const albedo_tint_map = exponent_texture && int_var("$phongalbedotint") != 0;
        ConVarRef r_rimlight("r_rimlight");
        bool const rim = (!r_rimlight.IsValid() || r_rimlight.GetBool()) && int_var("$rimlight") != 0;
        // The fast path (no bump, exponent texture, warp, rim, detail, self-illumination or tint by
        // base alpha, with an opaque base or the phong mask in it) clamps the exponent at 0.
        ITexture* base = nullptr;
        if (auto* var = DefinedMaterialVar(material, "$basetexture"); var && var->IsTexture())
            base = var->GetTextureValue();
        bool const fast_path = !is_texture("$bumpmap") && !exponent_texture && !albedo_tint_map
            && !is_texture("$phongwarptexture") && !rim && !is_texture("$detail")
            && (int_var("$basemapalphaphongmask") != 0 || (base && !base->IsTranslucent()))
            && !material->GetMaterialVarFlag(MATERIAL_VAR_SELFILLUM) && int_var("$blendtintbybasealpha") == 0;

        // A positive $phongexponent overrides the exponent texture's 1 + 149 * r (a white texture
        // without one); -1 selects the texture.
        float exponent = -1.0f;
        if (auto* value = DefinedMaterialVar(material, "$phongexponent"); value && value->GetFloatValue() > 0.0f)
            exponent = value->GetFloatValue();
        out_material.phong_exponent = fast_path ? (std::max)(exponent, 0.0f) : exponent;

        // The fast path never reads the tint.
        float tint[3] = {1.0f, 1.0f, 1.0f};
        if (auto* value = DefinedMaterialVar(material, "$phongtint"); value && !fast_path)
            value->GetVecValue(tint, 3);
        // All zeros: no constant tint, so the exponent texture's g tints by albedo, or white.
        if (tint[0] == 0.0f && tint[1] == 0.0f && tint[2] == 0.0f)
        {
            if (albedo_tint_map)
                out_material.flags |= Material::kPhongAlbedoTint;
            tint[0] = tint[1] = tint[2] = 1.0f;
        }
        std::copy(tint, tint + 3, out_material.phong_tint);

        if (rim)
        {
            out_material.flags |= Material::kRimLight;
            if (auto* value = DefinedMaterialVar(material, "$rimlightexponent"))
                out_material.rim_exponent = (std::max)(value->GetFloatValue(), 1.0f);
            if (auto* value = DefinedMaterialVar(material, "$rimlightboost"))
                out_material.rim_boost = value->GetFloatValue();
            if (exponent_texture && int_var("$rimmask") != 0)
                out_material.rim_mask = DefinedMaterialVar(material, "$rimmask")->GetFloatValue();
        }
        if (auto* value = DefinedMaterialVar(material, "$envmapfresnel"))
            out_material.envmap_fresnel = value->GetFloatValue();
    }
    else
    {
        ReadMaterialTint(material, "$phongtint", out_material.phong_tint);
        // LightmappedGeneric's InitParams defaults $phongexponent to 5.
        if (auto* value = DefinedMaterialVar(material, "$phongexponent"))
            out_material.phong_exponent = value->GetFloatValue();
    }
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

    ReadTextureTransform(material, "$basetexturetransform", out_material.base_transform);
    // Without $basetexturetransform2, LightmappedGeneric samples $basetexture2 with the base coordinates.
    std::copy(&out_material.base_transform[0][0], &out_material.base_transform[0][0] + 8, &out_material.base2_transform[0][0]);
    ReadTextureTransform(material, "$basetexturetransform2", out_material.base2_transform);

    // LightmappedGeneric always derives detail UVs from $basetexturetransform. VertexLitGeneric uses
    // $detailtexturetransform when it is defined. Both scale the result by $detailscale (default 4).
    std::copy(&out_material.base_transform[0][0], &out_material.base_transform[0][0] + 8, &out_material.detail_transform[0][0]);
    if (vertex_lit)
        ReadTextureTransform(material, "$detailtexturetransform", out_material.detail_transform);
    ApplyTextureScale(DefinedMaterialVar(material, "$detailscale"), out_material.detail_transform, 4.0f);
    if (two_texture)
    {
        // $texture2 rides in the detail slot, on the model coordinates with $texture2transform.
        float identity[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
        std::copy(&identity[0][0], &identity[0][0] + 8, &out_material.detail_transform[0][0]);
        ReadTextureTransform(material, "$texture2transform", out_material.detail_transform);
    }

    ReadTextureTransform(material, "$bumptransform", out_material.bump_transform);
    ReadTextureTransform(material, "$bumptransform2", out_material.bump2_transform);
    if (auto* value = DefinedMaterialVar(material, "$bumptransform2"); !value)
        ReadTextureTransform(material, "$bumptransform", out_material.bump2_transform);
    // lightmappedgeneric_ps2_3_x.h (no $bumpmask, which RenderNext does not support) samples
    // $bumpmap with the base coordinates; $bumpmap2 uses $bumptransform, or the base coordinates
    // when a $detail texture takes over that vertex shader constant.
    char const* shader_name = material->GetShaderName();
    if (!vertex_lit && shader_name
        && (Q_stristr(shader_name, "LightmappedGeneric") || Q_stristr(shader_name, "WorldVertexTransition")))
    {
        std::copy(&out_material.base_transform[0][0], &out_material.base_transform[0][0] + 8, &out_material.bump_transform[0][0]);
        IMaterialVar* detail = DefinedMaterialVar(material, "$detail");
        if (detail && detail->IsTexture())
            std::copy(&out_material.base_transform[0][0], &out_material.base_transform[0][0] + 8, &out_material.bump2_transform[0][0]);
        else
        {
            float identity[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
            std::copy(&identity[0][0], &identity[0][0] + 8, &out_material.bump2_transform[0][0]);
            ReadTextureTransform(material, "$bumptransform", out_material.bump2_transform);
        }
    }
    // The LightmappedGeneric pixel shader samples $blendmodulatetexture with the base coordinates.
    std::copy(&out_material.base_transform[0][0], &out_material.base_transform[0][0] + 8, &out_material.blend_mask_transform[0][0]);
    // VertexLitGeneric samples $envmapmask with the base coordinates too.
    if (vertex_lit)
        std::copy(&out_material.base_transform[0][0], &out_material.base_transform[0][0] + 8, &out_material.envmap_mask_transform[0][0]);
    else
        ReadTextureTransform(material, "$envmapmasktransform", out_material.envmap_mask_transform);
}
}

void SourceMaterialManager::Reset()
{
    material_ids_by_name_.clear();
    animated_layers_.clear();
    water_materials_.clear();
}

// Source's AnimatedTexture proxy advances material frame variables on bind.
// Evaluate shared material proxies once per frame, outside the draw loop.
void SourceMaterialManager::UpdateAnimatedTextures(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer,
    std::unordered_map<gpu::Image*, gpu::ImageLayout>& image_layouts, RenderScene& scene,
    SourceTextureManager& textures)
{
    uint32_t last = UINT32_MAX;
    IMaterial* source = nullptr;
    for (AnimatedLayer& layer : animated_layers_)
    {
        if (layer.material_id != last)
        {
            last = layer.material_id;
            source = FindNamedMaterial(layer.material_name.c_str());
            if (source && source->HasProxy())
                source->CallBindProxy(nullptr);
        }
        auto* var = DefinedMaterialVar(source, layer.frame_var);
        int frame = var ? var->GetIntValue() : 0;
        if (frame < 0 || frame >= layer.frames)
            frame = 0;
        if (frame == layer.frame)
            continue;
        layer.frame = frame;
        uint32_t texture = textures.LoadTexture(device, cmd_buffer, image_layouts, layer.texture_name.c_str(),
            layer.usage, frame);
        if (texture)
        {
            scene.materials.Data()[layer.material_id].*layer.field = texture;
            scene.materials.MarkDirtyRange(layer.material_id, 1);
        }
    }
    // The Water shader's $bumptransform, which its TextureScroll proxy moves.
    for (WaterMaterial const& water : water_materials_)
    {
        IMaterial* material = FindNamedMaterial(water.material_name.c_str());
        if (!material)
            continue;
        if (material->HasProxy())
            material->CallBindProxy(nullptr);
        Material& target = scene.materials.Data()[water.material_id];
        float rows[2][4];
        std::memcpy(rows, target.bump_transform, sizeof(rows));
        ReadTextureTransform(material, "$bumptransform", rows);
        if (std::memcmp(rows, target.bump_transform, sizeof(rows)) != 0)
        {
            std::memcpy(target.bump_transform, rows, sizeof(rows));
            scene.materials.MarkDirtyRange(water.material_id, 1);
        }
    }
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
    using Usage = SourceTextureManager::Usage;
    auto load_texture = [&](char const* parameter, Usage usage = Usage::kRaw,
                            char const* frame_var = nullptr, uint32_t Material::*field = nullptr)
    {
        std::string name;
        if (!ResolveTextureName(source_material, parameter, name))
            return 0u;
        int frame = 0;
        if (frame_var && field)
        {
            auto* var = DefinedMaterialVar(source_material, parameter);
            ITexture* tex = var && var->IsTexture() ? var->GetTextureValue() : nullptr;
            int frames = tex ? tex->GetNumAnimationFrames() : 1;
            if (frames > 1)
            {
                auto* value = DefinedMaterialVar(source_material, frame_var);
                if (value && value->GetIntValue() >= 0 && value->GetIntValue() < frames)
                    frame = value->GetIntValue();
                animated_layers_.push_back({scene.materials.Size(), material_name, name, frame_var,
                    usage, field, frames, frame});
            }
        }
        return texture_manager.LoadTexture(device, cmd_buffer, image_layouts, name.c_str(), usage, frame);
    };
    // Both LightmappedGeneric and VertexLitGeneric enable sRGB reads for the base textures
    // (samplers 0 and 7). Decode texels before filtering like the hardware does, keeping
    // alpha and all non-color texture reads in their original representation.
    char const* shader = source_material ? source_material->GetShaderName() : nullptr;
    bool vertex_lit = shader && (Q_stristr(shader, "VertexLitGeneric") || Q_stristr(shader, "UnlitGeneric"));
    material.flags |= Material::kSrgbAlbedo;
    material.albedo_texture_id = load_texture("$basetexture", Usage::kSrgb, "$frame", &Material::albedo_texture_id);
    material.albedo2_texture_id = load_texture("$basetexture2", Usage::kSrgb, "$frame2", &Material::albedo2_texture_id);
    if (material.alpha_test && material.blend == Material::kOpaque && material.albedo_texture_id)
    {
        auto* surface = DefinedMaterialVar(source_material, "$surfaceprop");
        char const* prop = surface ? surface->GetStringValue() : "";
        if (!Q_stricmp(prop, "chainlink") || !Q_stricmp(prop, "metalgrate"))
            material.flags |= Material::kGrate;
    }

    // Detail sampler sRGB state: LightmappedGeneric only for mode 1 (additive), VertexLitGeneric
    // for every mode except 0 (mod2x). LightmappedGeneric also switches ssbump details to 10/11.
    if (auto* detail = DefinedMaterialVar(source_material, "$detail"); detail && detail->IsTexture())
    {
        ITexture* detail_texture = detail->GetTextureValue();
        if (!vertex_lit && detail_texture && !detail_texture->IsError()
            && (detail_texture->GetFlags() & TEXTUREFLAGS_SSBUMP))
        {
            bool has_bump = DefinedMaterialVar(source_material, "$bumpmap") != nullptr;
            material.detail_mode = has_bump ? 10u : 11u;
        }
    }
    bool const srgb_detail = vertex_lit ? material.detail_mode != 0 : material.detail_mode == 1;
    material.detail_texture_id = load_texture("$detail", srgb_detail ? Usage::kSrgb : Usage::kRaw, "$detailframe", &Material::detail_texture_id);
    if (shader && Q_stristr(shader, "UnlitTwoTexture"))
        material.detail_texture_id = load_texture("$texture2", Usage::kSrgb, "$frame2", &Material::detail_texture_id); // sampler 1 reads sRGB
    // Eyes (eyes_dx8_dx9_helper.cpp): sampler 1 reads $iris as sRGB at the eyeball's iris projection.
    // The procedural $glint (studiorender's _rt_eyeglint) is not drawn yet.
    if (shader && (!Q_stricmp(shader, "Eyes") || !Q_stricmp(shader, "Eyes_dx9") || !Q_stricmp(shader, "SDK_Eyes")
        || !Q_stricmp(shader, "SDK_Eyes_dx9")))
    {
        material.flags |= Material::kEyes;
        material.detail_texture_id = load_texture("$iris", Usage::kSrgb, "$irisframe", &Material::detail_texture_id);
    }
    // The Water shader binds $normalmap at $bumpframe; its $bumpmap is the DX8 du/dv map.
    bool const water = (material.flags & Material::kWater) != 0;
    if (water)
    {
        ResolveWaterProperties(source_material, material);
        material.bump_texture_id = load_texture("$normalmap", Usage::kRaw, "$bumpframe", &Material::bump_texture_id);
        water_materials_.push_back({scene.materials.Size(), material_name});
    }
    else
        material.bump_texture_id = load_texture("$bumpmap", Usage::kRaw, "$bumpframe", &Material::bump_texture_id);
    material.bump2_texture_id = load_texture("$bumpmap2", Usage::kRaw, "$bumpframe2", &Material::bump2_texture_id);
    material.blend_mask_id = load_texture("$blendmodulatetexture");
    // Only VertexLitGeneric has $selfillummask, and only together with $selfillum.
    if (vertex_lit && (material.flags & Material::kSelfIllum))
        material.selfillum_mask_id = load_texture("$selfillummask");
    // GetTextureValue for env_cubemap can point to the last probe bound by Source.
    if (source_material && source_material->UsesEnvCubemap())
    {
        material.flags |= Material::kLocalCubemap;
        material.envmap_id = texture_manager.LoadTexture(device, cmd_buffer, image_layouts, scene.default_cubemap.c_str(), Usage::kCubemap);
    }
    else
        material.envmap_id = load_texture("$envmap", Usage::kCubemap, "$envmapframe", &Material::envmap_id);
    material.envmap_mask_id = load_texture("$envmapmask", Usage::kRaw, "$envmapmaskframe", &Material::envmap_mask_id);
    // skin_dx9_helper binds the exponent texture for its tint and rim masks even when a positive
    // $phongexponent overrides its exponent.
    if (material.flags & Material::kPhong)
    {
        material.phong_exponent_id = load_texture("$phongexponenttexture");
        material.phong_warp_id = load_texture("$phongwarptexture");
    }
    // VertexLitGeneric's bump path and the skin shader warp the lights' diffuse term; neither
    // does it in the flashlight pass, which RenderNext lights apart.
    // Not with $selfillumfresnel (vertexlitgeneric_dx9_helper LIGHTWARPTEXTURE combo).
    auto* selfillum_fresnel = DefinedMaterialVar(source_material, "$selfillumfresnel");
    if (shader && Q_stristr(shader, "VertexLitGeneric")
        && !((material.flags & Material::kSelfIllum) && selfillum_fresnel && selfillum_fresnel->GetIntValue()))
        material.light_warp_id = load_texture("$lightwarptexture");

    uint32_t material_id = scene.materials.Append(material).offset;
    material_ids_by_name_.emplace(material_name, material_id);
    return material_id;
}

