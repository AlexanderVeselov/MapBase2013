// The Water shader's surface (materialsystem/stdshaders/water.cpp): DrawReflectionRefraction
// (water_ps2x_helper.h DrawWater) and DrawCheapWater (WaterCheap_ps2x.fxc), above the water.
#include "render_surface.hlsli"

// The main view's water reflection and refraction (_rt_WaterReflection, _rt_WaterRefraction), read
// like Source's sRGB samplers: the 8-bit targets through their sRGB views, the HDR ones linear.
// The refraction's alpha is the depth of the water (WRITEWATERFOGTODESTALPHA).
Texture2D g_water_reflection : register(t7, space3);
Texture2D g_water_refraction : register(t8, space3);

// GammaToLinear of the dx9 helpers (SetPixelShaderConstantGammaToLinear).
float3 WaterGammaToLinear(float3 color)
{
    return pow(max(color, 0.0f), 2.2f);
}

// Water_vs20 / WaterCheap_vs20 MULTITEXTURE: two more layers at 45 degrees and at 0.45 scale,
// scrolled by $scroll1 and $scroll2.
float4 WaterExtraBumpCoords(float2 uv, MaterialData material)
{
    float4 offsets = g_time * material.water_scroll;
    float f45x = uv.x + uv.y;
    float f45y = uv.y - uv.x;
    return float4(f45x * 0.1f + offsets.x, f45y * 0.1f + offsets.y, uv.y * 0.45f + offsets.z, uv.x * 0.45f + offsets.w);
}

// The normal map texel with its alpha, decoded to [-1, 1] (NORMAL_DECODE_NONE). MULTITEXTURE
// averages three layers with 0.33, as the shader does.
float4 WaterNormal(MaterialData material, float2 uv)
{
    float2 uv_x = ddx(uv);
    float2 uv_y = ddy(uv);
    float4 normal = SampleMaterial(material.bump_texture_id, material.bump_transform, uv, uv_x, uv_y);
    [branch] if ((material.water_flags & WATER_MULTITEXTURE) != 0)
    {
        // The extra layers use the base coordinates, without $bumptransform.
        static const float4 kIdentity[2] = {float4(1, 0, 0, 0), float4(0, 1, 0, 0)};
        float4 extra = WaterExtraBumpCoords(uv, material);
        float4 normal1 = SampleMaterial(material.bump_texture_id, kIdentity, extra.xy, ddx(extra.xy), ddy(extra.xy));
        float4 normal2 = SampleMaterial(material.bump_texture_id, kIdentity, extra.zw, ddx(extra.zw), ddy(extra.zw));
        normal = 0.33f * (normal + normal1 + normal2);
    }
    normal.xyz = normal.xyz * 2.0f - 1.0f;
    return normal;
}

// The face's tangent frame: tangent S, tangent T and the normal, as the water vertex shaders read them.
void WaterTangentFrame(PSInput input, out float3 s, out float3 t, out float3 n)
{
    n = input.normal;
    s = input.tangent.xyz;
    t = cross(input.normal, s) * input.tangent.w;
}

// Source's pixel fog of the view, blended over the shaded color (FinalOutput, BlendPixelFog).
float3 WaterApplyFog(float3 color, MaterialData material, float3 world_position)
{
    if (g_fog_mode == 0 || (material.flags & MATERIAL_NO_FOG) != 0)
        return color;
    return lerp(color, SrgbToLinear(g_fog_color) * g_linear_tone_scale, ComputeFogFactor(world_position));
}
