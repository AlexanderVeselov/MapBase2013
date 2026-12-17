// The player's flashlight as a RenderNext spot light: Source's projected
// texture (common_flashlight_fxc.h DoFlashlight, DoSpecularFlashlight and
// lightmappedgeneric_flashlight_ps2x.fxc), shadowed by RenderShadowmapsTask.

Texture2D<float> g_flashlight_depth : register(t6, space3);

// FlashlightOcclusion: DynamicOcclusion on the flashlight's own map. Its
// cascade stores the near plane in fade_start.
// radius: PCF disk in texture space.
float FlashlightOcclusion(float3 p, float3 normal, float radius)
{
    SunCascade c = g_cascades[g_flashlight_slot];
    float3 delta = p - g_flashlight_origin;
    float3 n = dot(normal,delta) > 0 ? -normal : normal;
    float distance = length(delta);
    float cosine = saturate(dot(n,-delta) / max(distance,1e-4));
    float texel = c.texel_size * mul(float4(p,1),c.world_to_shadow).w;
    p += n * (texel * (1 + 2 * (1 - cosine)));
    delta = p - g_flashlight_origin;
    float4 clip = mul(float4(p,1),c.world_to_shadow);
    if (clip.z <= 0 || clip.z >= clip.w) return 0;
    float3 ndc = clip.xyz / clip.w;
    float2 uv = ndc.xy * float2(.5,-.5) + .5;
    float texels = rcp(c.inv_resolution);
    float2 grid = uv * texels - .5;
    if (any(grid < 0) || any(grid > texels-1)) return 0;

    float near_z = c.fade_start;
    float b = -near_z * c.split_depth / (c.split_depth - near_z);
    float facing = dot(normal,delta);
    float2 projected = mul(float4(normal,0),c.world_to_shadow).xy * float2(1,-1);
    float tangent = .5 * c.texel_size * texels;
    float2 slope = b * c.texel_size * tangent * projected * (facing < 0 ? -1 : 1)
        / max(abs(facing), .04 * clip.w);
    float bias = 2.e-7 + abs(b) * c.texel_size * .04 / clip.w;
    float rotation = ShadowNoise() * 6.2831853;
    float shadow = 0;
    [unroll] for (uint i = 0; i < kLocalShadowTaps; ++i)
    {
        float angle = i * 2.3999632 + rotation;
        float2 d = radius * texels * sqrt((i + .5) / kLocalShadowTaps) * float2(cos(angle), sin(angle));
        float2 tap = clamp(grid + d, 0, texels - 1.001);
        float2 base = floor(tap), f = tap - base;
        float4 lit = g_flashlight_depth.GatherCmp(g_shadowmap_sampler, (base + 1) / texels,
            ndc.z + dot(slope,tap - grid) - bias);
        shadow += 1 - lerp(lerp(lit.w,lit.z,f.x), lerp(lit.x,lit.y,f.x), f.y);
    }
    return shadow / kLocalShadowTaps;
}

// Diffuse irradiance of the flashlight, before albedo. Phong surfaces add the highlight:
// DoSpecularFlashlight's (skin) is masked by the diffuse term, LightmappedGeneric's
// (brush_phong) only by the attenuated color.
float3 EvaluateFlashlight(float3 p, float3 plane, float3 N, bool phong, float3 reflection, float exponent,
    inout float3 specular, bool brush_phong = false)
{
    if ((g_flashlight_flags & 1) == 0) return 0;
    float4 projected = mul(float4(p,1), g_flashlight_matrix);
    if (projected.w <= 0) return 0;
    float3 coords = projected.xyz / projected.w;
    // Blixibon's clip: cookies without clamp addressing stay in the frustum.
    if (any(coords < 0) || any(coords > 1)) return 0;
    float3 color = g_textures[g_flashlight_texture & 0xffff].SampleLevel(g_lightmap_sampler, coords.xy, 0).rgb
        * g_flashlight_color;

    float3 delta = g_flashlight_origin - p;
    float d2 = dot(delta,delta);
    float dist = sqrt(d2);
    float far_z = g_flashlight_attenuation.w;
    // RemapValClamped(dist, farZ, 0.6 * farZ, 0, 1)
    float end_falloff = saturate((dist - far_z) / (-.4 * far_z));
    float atten = saturate(end_falloff * dot(g_flashlight_attenuation.xyz, float3(1, 1/dist, 1/d2)));

    [branch] if (g_flashlight_flags & 2)
    {
        float shadow = 1 - FlashlightOcclusion(p, plane, g_flashlight_filter);
        float attenuated = lerp(shadow, 1, g_flashlight_shadow_atten);
        color *= saturate(lerp(attenuated, shadow, atten));
    }

    float3 L = delta / max(dist, 1e-4);
    float3 diffuse = color * (atten * saturate(dot(N, L)));
    if (phong)
        specular += (brush_phong ? color * atten : diffuse) * PhongTerm(saturate(dot(reflection, L)), exponent);
    return diffuse;
}
