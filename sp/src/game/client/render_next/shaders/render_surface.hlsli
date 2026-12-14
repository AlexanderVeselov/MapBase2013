struct PSInput
{
    float4 position : SV_POSITION;
    float3 normal : NORMAL;
    float2 texcoord : TEXCOORD0;
    float2 lightmap_texcoord : TEXCOORD1;
    uint material_index : TEXCOORD2;
    float3 color : TEXCOORD3;
    float4 curr_clip_position : TEXCOORD4;
    float4 prev_clip_position : TEXCOORD5;
    float3 world_position : TEXCOORD6;
    nointerpolation uint lighting_kind : TEXCOORD7;
    nointerpolation uint lightmap_index : TEXCOORD8;
    float blend_weight : TEXCOORD9;
    nointerpolation uint ambient_cube_offset : TEXCOORD10;
    nointerpolation float4 modulation : TEXCOORD11;
    nointerpolation uint local_cubemap : TEXCOORD12;
    float4 tangent : TEXCOORD13;
};

static const uint RENDER_NEW_MAX_TEXTURES = 2048;
static const uint RENDER_NEXT_MAX_SHADOWMAPS = 4;

#include "scene_lighting.hlsli"

struct Light
{
    float3 direction;
    uint shadowmap_index;
    float3 radiance;
};

struct FaceLightmap
{
    uint styles;
    uint samples_per_style;
    float direction_stride;
    float style_stride;
    uint ldr_transfer;
};

StructuredBuffer<FaceLightmap> g_face_lightmaps : register(t10);
StructuredBuffer<float> g_light_styles : register(t11);

Texture2D g_textures[RENDER_NEW_MAX_TEXTURES] : register(t0, space1);
Texture2D g_lightmap : register(t0, space3);
Texture2D<float> g_shadowmaps[RENDER_NEXT_MAX_SHADOWMAPS] : register(t0, space4);
TextureCube g_cubemaps[RENDER_NEW_MAX_TEXTURES] : register(t0, space5);
StructuredBuffer<Light> g_scene_lights : register(t7);
#include "sun_cascades.hlsli"
Texture2D g_no_sun : register(t1, space3);
// r_dynamic_shadows 2: sun visibility traced per pixel of the opaque pass (RayTracingTask).
Texture2D<float> g_rt_sun_visibility : register(t2, space3);
// r_rendernext_rt_reflections: radiance seen along each opaque pixel's envmap reflection, a = 0 where
// the ray left the map or reached the sky and the cubemap stays.
Texture2D<float4> g_rt_reflection : register(t3, space3);
static const uint SUN_SHADOWS_RT = 2;
// The ray traced images match only the pixels of the opaque pass; translucents keep the baked sun
// and the cubemaps.
static bool s_opaque_pixel = false;
static uint2 s_pixel = 0;
// Set when shading a reflection ray's hit (rt_reflect_shade.cs): static lighting only (lightmaps, vertex
// lighting, ambient cubes, baked sun visibility), and no tone scale or fog, which the receiver applies.
static bool s_reflection_hit = false;
// The envmap reflection direction ShadeSurface computed, before parallax correction (rt_prepass.ps).
static float3 s_envmap_direction = 0;
static bool s_envmap_active = false;
// r_rendernext_rt_reflections 2 shows what the reflection rays saw.
static float4 s_traced_reflection = 0;

#ifdef RN_SURFACE_COMPUTE
// Compute shaders have no derivatives or discard: the caller sets the surface footprint, and alpha
// testing happens while tracing.
static float2 s_uv_x = 0;
static float2 s_uv_y = 0;
static float3 s_position_x = 0;
static float3 s_position_y = 0;
#define SURFACE_DISCARD
#define SURFACE_CLIP(x)
#else
#define SURFACE_DISCARD discard
#define SURFACE_CLIP(x) clip(x)
#endif
SamplerState g_sampler : register(s0, space2);
SamplerState g_lightmap_sampler : register(s1, space2);
SamplerComparisonState g_shadowmap_sampler : register(s2, space2);

float3 SrgbToLinear(float3 color)
{
    float3 use_linear = step(color, float3(0.04045f, 0.04045f, 0.04045f));
    float3 linear_low = color / 12.92f;
    float3 linear_high = pow((color + 0.055f) / 1.055f, 2.4f);
    return lerp(linear_high, linear_low, use_linear);
}

float3 LinearToSrgb(float3 color)
{
    color = saturate(color);
    float3 use_linear = step(color, float3(0.0031308f, 0.0031308f, 0.0031308f));
    float3 srgb_low = color * 12.92f;
    float3 srgb_high = 1.055f * pow(color, 1.0f / 2.4f) - 0.055f;
    return lerp(srgb_high, srgb_low, use_linear);
}

// Separable cubic B-spline PCF. Each comparison is against the depth
// of the receiving triangle at that texel center, not at the kernel center.
float4 CubicWeights(float t)
{
    float s = 1-t;
    return float4(s*s*s, 4-6*t*t+3*t*t*t, 4-6*s*s+3*s*s*s, t*t*t) / 6;
}

float SampleSunCascade(uint index, float3 position, float3 plane_normal)
{
    SunCascade c = g_cascades[index];
    float3 ndc = mul(float4(position,1),c.world_to_shadow).xyz;
    float2 uv = ndc.xy*float2(.5,-.5)+.5;
    float2 grid = uv/c.inv_resolution-.5;
    float2 f = frac(grid);
    float4 wx = CubicWeights(f.x), wy = CubicWeights(f.y);
    // For the orthographic projection, transforming the plane normal
    // directly avoids derivatives of UVs across cascade boundaries.
    float3 projected = mul(float4(plane_normal,0),c.world_to_shadow).xyz;
    float inv_depth = length(float3(c.world_to_shadow[0].z,c.world_to_shadow[1].z,c.world_to_shadow[2].z));
    float facing = projected.z/inv_depth;
    float radius = .5*c.texel_size/c.inv_resolution;
    float2 slope = projected.xy*float2(-radius,radius);
    slope *= (facing < 0 ? -1 : 1)/max(abs(facing),.025);
    float depth_step = c.texel_size*inv_depth;
    // D32 rounding plus a small rasterization guard. No fixed clip-space
    // slope bias or large normal offset that detaches contact shadows.
    float bias = 2.e-7 + depth_step*(.012 + .004*(abs(slope.x)+abs(slope.y)));
    float result = 0;
    [unroll] for (int y=0;y<4;++y)
    [unroll] for (int x=0;x<4;++x)
    {
        float2 delta = float2(x-1,y-1)-f;
        float z = ndc.z + dot(slope,delta)*depth_step - bias;
        result += wx[x]*wy[y]*g_shadowmaps[NonUniformResourceIndex(index)].SampleCmpLevelZero(
            g_shadowmap_sampler,uv+delta*c.inv_resolution,z);
    }
    return result;
}

float SunDepth(float3 p)
{
    return dot(p-g_camera_origin,g_camera_forward);
}

float BakedSunWeight(float depth)
{
    SunCascade last = g_cascades[RENDER_NEXT_MAX_SHADOWMAPS-1];
    return smoothstep(last.fade_start,last.split_depth,depth);
}

float SunVisibility(float3 p, float3 plane_normal, float depth)
{
    uint i = uint(depth > g_cascades[0].split_depth) + uint(depth > g_cascades[1].split_depth)
        + uint(depth > g_cascades[2].split_depth);
    SunCascade c = g_cascades[i];
    float visible = SampleSunCascade(i,p,plane_normal);
    [branch] if (i < RENDER_NEXT_MAX_SHADOWMAPS-1 && depth > c.fade_start)
    {
        float t = smoothstep(c.fade_start,c.split_depth,depth);
        visible = lerp(visible,SampleSunCascade(i+1,p,plane_normal),t);
    }
    return visible;
}

float RtSunVisibility()
{
    return g_rt_sun_visibility.Load(int3(s_pixel, 0));
}

float ModelSunVisibility(Light light, float3 p, float3 plane_normal, float far_visibility)
{
    if (light.shadowmap_index >= RENDER_NEXT_MAX_SHADOWMAPS) return 1;
    if (s_reflection_hit) return far_visibility;
    if (g_sun_shadow_mode == SUN_SHADOWS_RT)
        return s_opaque_pixel ? RtSunVisibility() : far_visibility;
    float depth = SunDepth(p);
    float fade = BakedSunWeight(depth);
    if (fade >= 1) return far_visibility;
    return lerp(SunVisibility(p,plane_normal,depth),far_visibility,fade);
}

float3 EvaluateShadowedModelLighting(float3 position, float3 normal, float3 plane_normal, float far_visibility)
{
    Light light = g_scene_lights[0];
    float diffuse = saturate(dot(normal,-light.direction));
    if (diffuse <= 0) return 0;
    return light.radiance * diffuse * ModelSunVisibility(light,position,plane_normal,far_visibility);
}

static const float3 kBumpBasis[3] = {
    float3(0.81649661f, 0.0f, 0.57735026f),
    float3(-0.40824834f, 0.70710677f, 0.57735026f),
    float3(-0.40824822f, -0.70710683f, 0.57735026f)
};

float4 SampleMaterial(uint texture_id, float4 rows[2], float2 uv, float2 uv_x, float2 uv_y)
{
    float2 coordinates = TransformMaterialUV(uv, rows);
    float2 dx = float2(dot(rows[0].xy, uv_x), dot(rows[1].xy, uv_x));
    float2 dy = float2(dot(rows[0].xy, uv_y), dot(rows[1].xy, uv_y));
    return g_textures[NonUniformResourceIndex(texture_id)].SampleGrad(g_sampler, coordinates, dx, dy);
}

float4 ApplyDetail(float4 base, float4 detail, uint mode, float factor)
{
    switch (mode)
    {
    case 0: base.rgb *= lerp(1.0f, 2.0f * detail.rgb, factor); break;
    case 1: base.rgb += factor * detail.rgb; break;
    case 2: base.rgb = lerp(base.rgb, detail.rgb, factor * detail.a); break;
    case 3: base = lerp(base, detail, factor); break;
    case 4:
        base.rgb = lerp(base.rgb, detail.rgb, factor * (1.0f - base.a));
        base.a = detail.a;
        break;
    case 7: base.rgb *= lerp(1.0f, 2.0f * lerp(detail.r, detail.a, base.a), factor); break;
    case 8: base = lerp(base, base * detail, factor); break;
    case 9: base.a *= lerp(1.0f, detail.a, factor); break;
    case 11: base.rgb *= dot(detail.rgb, float3(0.6666667f, 0.6666667f, 0.6666667f)); break;
    }
    return base;
}

// LDR lightmap page round trip, as bsp_loader.cpp ConvertLdrLightmapLuxels does on the CPU for
// unstyled faces: the engine packs LinearToGamma(light) / overbright into 8 bits after summing the
// styles, and the shader reads it with an sRGB decode scaled by GammaToLinear(overbright).
static const float kLdrLightmapScale = 4.5947938f; // pow(2, 2.2)

float3 LdrColorClamp(float3 color)
{
    float peak = max(color.r, max(color.g, color.b));
    return peak > 1.0f ? color / peak : color;
}

float3 DecodeLdrLightmap(float3 packed)
{
    packed = round(saturate(LdrColorClamp(max(packed, 0.0f))) * 255.0f) / 255.0f;
    return kLdrLightmapScale * SrgbToLinear(packed);
}

void PackLdrLightmap(inout float3 sums[4], bool bumped)
{
    // mathlib LinearToLightmap quantizes linear light to 1/1024 steps over 0..4 first.
    [unroll]
    for (int q = 0; q < 4; ++q)
        sums[q] = min(round(max(sums[q], 0.0f) * 1024.0f), 4095.0f) / 1024.0f;
    sums[0] = pow(sums[0], 1.0f / 2.2f) * 0.5f;
    if (bumped)
    {
        // Directional maps are rescaled so their average matches the packed flat map.
        float3 average = (sums[1] + sums[2] + sums[3]) / 3.0f;
        float3 scale = average > 0.0f ? sums[0] / max(average, 1e-12f) : 0.0f;
        [unroll]
        for (int i = 1; i < 4; ++i)
            sums[i] *= scale;

        // Redistribute overbright directional values like Source's LDR packer: brightest first,
        // half of the excess going to each other direction.
        uint order[3] = {3u, 2u, 1u};
        float peaks[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        [unroll]
        for (int j = 1; j < 4; ++j)
            peaks[j] = max(sums[j].r, max(sums[j].g, sums[j].b));
        if (peaks[order[0]] < peaks[order[1]]) { uint t = order[0]; order[0] = order[1]; order[1] = t; }
        if (peaks[order[1]] < peaks[order[2]]) { uint t = order[1]; order[1] = order[2]; order[2] = t; }
        if (peaks[order[0]] < peaks[order[1]]) { uint t = order[0]; order[0] = order[1]; order[1] = t; }
        [unroll]
        for (int k = 0; k < 3; ++k)
        {
            uint direction = order[k];
            float peak = max(sums[direction].r, max(sums[direction].g, sums[direction].b));
            if (peak <= 1.0f)
                continue;
            float3 excess = sums[direction] * ((peak - 1.0f) / peak);
            sums[direction] -= excess;
            [unroll]
            for (int m = 0; m < 3; ++m)
                if (order[m] != direction)
                    sums[order[m]] += excess * 0.5f;
        }
    }
    [unroll]
    for (int n = 0; n < 4; ++n)
        sums[n] = DecodeLdrLightmap(sums[n]);
}

float3 ReadBakedLight(Texture2D atlas, float2 uv, FaceLightmap face, float3 weights, bool use_bump)
{
    if ((face.styles & 255u) == 255u)
        return 1.0f;

    bool const bumped = face.samples_per_style == 4;
    // [0] is the flat map, [1..3] the bump basis directions; all are summed over styles.
    float3 sums[4] = {float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0)};
    [loop]
    for (uint slot = 0; slot < 4; ++slot)
    {
        uint style = (face.styles >> (slot * 8)) & 255u;
        if (style == 255u)
            break;

        float intensity = g_light_styles[style];
        if (intensity == 0.0f)
            continue;

        float2 sample_uv = uv + float2(0, face.style_stride * slot);
        sums[0] += intensity * atlas.SampleLevel(g_lightmap_sampler, sample_uv, 0).rgb;
        if (use_bump && bumped)
        {
            [unroll]
            for (int i = 1; i < 4; ++i)
            {
                float2 bump_uv = sample_uv + float2(face.direction_stride * i, 0);
                sums[i] += intensity * atlas.SampleLevel(g_lightmap_sampler, bump_uv, 0).rgb;
            }
        }
    }

    if (face.ldr_transfer != 0)
        PackLdrLightmap(sums, use_bump && bumped);

    if (use_bump && bumped)
        return sums[1] * weights[0] + sums[2] * weights[1] + sums[3] * weights[2];
    return sums[0];
}

// Unit tangent and bitangent orthogonal to the unit normal, oriented along the texture's u and v.
bool BuildTangentFrame(float3 normal, float3 position_x, float3 position_y, float2 uv_x, float2 uv_y,
    out float3 tangent, out float3 bitangent)
{
    float determinant = uv_x.x * uv_y.y - uv_x.y * uv_y.x;
    tangent = position_x * uv_y.y - position_y * uv_x.y;
    tangent -= normal * dot(normal, tangent);
    float tangent_length = dot(tangent, tangent);
    bitangent = 0.0f;
    // Per-pixel derivatives shrink as the camera nears the surface, so the degeneracy tests are
    // relative to their scale: absolute epsilons dropped the bump on scattered pixels up close.
    float uv_scale = dot(uv_x, uv_x) * dot(uv_y, uv_y);
    float tangent_scale = dot(position_x, position_x) * dot(uv_y, uv_y) + dot(position_y, position_y) * dot(uv_x, uv_x);
    if (determinant * determinant <= 1e-12f * uv_scale || tangent_length <= 1e-8f * tangent_scale)
        return false;

    float3 uv_bitangent = (position_y * uv_x.x - position_x * uv_y.x) * sign(determinant);
    tangent *= sign(determinant) * rsqrt(tangent_length);
    bitangent = cross(normal, tangent);
    bitangent *= sign(dot(bitangent, uv_bitangent));
    return true;
}

float3 SampleAmbientCube(uint offset, float3 normal)
{
    uint3 opposite = uint3(normal < 0.0f);
    float3 weights = normal * normal;
    return weights.x * g_scene_ambient_cubes[offset + opposite.x].rgb
        + weights.y * g_scene_ambient_cubes[offset + 2 + opposite.y].rgb
        + weights.z * g_scene_ambient_cubes[offset + 4 + opposite.z].rgb;
}

float3 SampleReflection(uint texture_id, float3 direction)
{
    // texCUBE: the hardware picks the face, filters across face edges and decodes sRGB per texel.
#ifdef RN_SURFACE_COMPUTE
    return g_cubemaps[NonUniformResourceIndex(texture_id)].SampleLevel(g_sampler, direction, 0).rgb;
#else
    return g_cubemaps[NonUniformResourceIndex(texture_id)].SampleGrad(g_sampler, direction,
        ddx(direction), ddy(direction)).rgb;
#endif
}

float3 CorrectReflectionParallax(float3 reflection, float3 position, MaterialData material)
{
    float4 world_position = float4(position, 1.0f);
    float3 box_position = float3(dot(world_position, material.envmap_bounds[0]),
        dot(world_position, material.envmap_bounds[1]), dot(world_position, material.envmap_bounds[2]));
    float3 box_direction = float3(dot(reflection, material.envmap_bounds[0].xyz),
        dot(reflection, material.envmap_bounds[1].xyz), dot(reflection, material.envmap_bounds[2].xyz));
    float3 sign_dir = lerp(-1.0f, 1.0f, step(0.0f, box_direction));
    float3 reciprocals = sign_dir / max(abs(box_direction), 1e-6f);
    // Mapbase's OBB maps the probe volume to [0, 1] (lightmappedgeneric_ps2_3_x.h PARALLAXCORRECT).
    float3 exit = max((1.0f - box_position) * reciprocals, -box_position * reciprocals);
    float distance_to_exit = min(exit.x, min(exit.y, exit.z));
    return position + reflection * distance_to_exit - material.envmap_origin;
}

float3 EvaluateDirectionalPhong(float3 position, float3 plane_normal, float3 normal, float3 eye_reflection,
    float exponent, float far_visibility)
{
    float3 specular = 0.0f;
    [loop]
    for (uint i = 0; i < g_directional_light_count; ++i)
    {
        Light light = g_scene_lights[i];
        float3 to_light = normalize(-light.direction);
        float diffuse = saturate(dot(normal, to_light));
        if (diffuse > 0.0f)
        {
            float spec = pow(saturate(dot(eye_reflection, to_light)), exponent);
            specular += light.radiance * diffuse * spec * ModelSunVisibility(light, position, plane_normal, far_visibility);
        }
    }
    return specular;
}

float ComputeFogFactor(float3 world_position)
{
    float inv_range = rcp(max(g_fog_end - g_fog_start, 1e-5f));
    if (g_fog_mode == 2)
        return saturate((g_fog_z - world_position.z - 2.0f) * inv_range);
    // Source's BlendPixelFog squares only the density-limited range fog.
    // Source's shaders feed range fog the clip-space z (projPos.z), not the radial distance.
    float clip_z = dot(world_position - g_camera_origin, g_camera_forward) * g_fog_depth_scale + g_fog_depth_bias;
    float range = (clip_z - g_fog_start) * inv_range;
    float fog = saturate(min(g_fog_max_density, range));
    return fog * fog;
}

float4 ShadeSurface(PSInput input, bool translucent_pass, bool front_face)
{
    MaterialData material = g_scene_materials[input.material_index];
    s_opaque_pixel = !translucent_pass;
    s_pixel = uint2(input.position.xy);
    float2 uv = input.texcoord;
#ifdef RN_SURFACE_COMPUTE
    float2 uv_x = s_uv_x;
    float2 uv_y = s_uv_y;
    float3 position_x = s_position_x;
    float3 position_y = s_position_y;
#else
    float2 uv_x = ddx(uv);
    float2 uv_y = ddy(uv);
    float3 position_x = ddx(input.world_position);
    float3 position_y = ddy(input.world_position);
#endif

    float4 base = SampleMaterial(material.albedo_texture_id, material.base_transform, uv, uv_x, uv_y);
    if ((material.flags & MATERIAL_SRGB_ALBEDO) == 0)
        base.rgb = SrgbToLinear(base.rgb);
    float blend_weight = saturate(input.blend_weight);
    [branch]
    if (material.albedo2_texture_id != 0)
    {
        if (material.blend_mask_id != 0)
        {
            float2 mask = SampleMaterial(material.blend_mask_id, material.blend_mask_transform, uv, uv_x, uv_y).rg;
            // FANCY_BLENDING: smoothstep(max(0, g - r), min(1, g + r), blend).
            float min_blend = saturate(mask.g - mask.r);
            float max_blend = max(saturate(mask.g + mask.r), min_blend + 1.0f / 255.0f);
            blend_weight = smoothstep(min_blend, max_blend, blend_weight);
        }
        float4 layer = SampleMaterial(material.albedo2_texture_id, material.base2_transform, uv, uv_x, uv_y);
        if ((material.flags & MATERIAL_SRGB_ALBEDO) == 0)
            layer.rgb = SrgbToLinear(layer.rgb);
        base = lerp(base, layer, blend_weight);
    }

    // mat_fullbright 2 binds TEXTURE_GREY (128, read as sRGB) and drops detail/specular.
    if (g_fullbright == 2)
        base.rgb = SrgbToLinear(128.0f / 255.0f);
    float base_alpha = base.a;
    float4 detail = 1.0f;
    [branch]
    if (material.detail_texture_id != 0 && g_fullbright != 2)
    {
        // The texture view already matches the dx9 sampler sRGB state for this shader and mode.
        detail = SampleMaterial(material.detail_texture_id, material.detail_transform, uv, uv_x, uv_y);
        detail.rgb *= material.detail_tint;
        base = ApplyDetail(base, detail, material.detail_mode, material.detail_factor);
    }

    // LightmappedGeneric takes opacity from the blended base layer before applying detail.
    float alpha = input.lighting_kind == 0 ? base_alpha : base.a;
    if ((material.flags & (MATERIAL_ENVMAP_BASE_ALPHA | MATERIAL_SELFILLUM)) != 0)
        alpha = 1.0f;
    alpha *= material.opacity;
    if ((material.flags & MATERIAL_OPAQUE_ALPHA) != 0)
        alpha = 1.0f;
    bool coverage = input.lighting_kind == 1 && material.alpha_test != 0 && material.blend == 0
        && g_coverage_samples > 1;
    if (coverage)
    {
        // Resolve alpha-to-coverage on the single-sample DX12 target. Keep opaque texels
        // in the depth buffer and blend fractional coverage only once, on front faces.
        alpha = round(saturate(alpha) * g_coverage_samples) / g_coverage_samples;
        bool full = alpha == 1.0f && input.modulation.a >= 1.0f;
        if (translucent_pass ? (full || !front_face || alpha == 0.0f) : !full)
            SURFACE_DISCARD;
    }
    else
    {
        if (material.alpha_test != 0)
        {
            float reference = material.alpha_test_reference > 0.0f ? material.alpha_test_reference : 0.5f;
            SURFACE_CLIP(alpha - reference);
        }
        if (material.blend == 0)
            alpha = 1.0f;
    }

    float3 lighting = 1.0f;
    float3 normal = normalize(input.normal);
    float3 plane_normal = cross(position_x,position_y);
    plane_normal *= rsqrt(max(dot(plane_normal,plane_normal),1.e-24));
    // LightmappedGeneric reflects off the normal map texel moved to world space without
    // normalizing it or the interpolated basis.
    float3 envmap_normal = input.normal;
    float normal_alpha = 1.0f;
    float3 phong_color = 0.0f;
    [branch]
    if ((material.flags & MATERIAL_UNLIT) == 0)
    {
        float3 bump_weights = 1.0f / 3.0f;
        bool use_bump = material.bump_texture_id != 0;
        [branch]
        if (use_bump)
        {
            float4 bump_sample = SampleMaterial(material.bump_texture_id, material.bump_transform, uv, uv_x, uv_y);
            if (material.bump2_texture_id != 0)
            {
                float4 second = SampleMaterial(material.bump2_texture_id, material.bump2_transform, uv, uv_x, uv_y);
                bump_sample = lerp(bump_sample, second, blend_weight);
            }
            float3 bump = bump_sample.rgb;
            normal_alpha = bump_sample.a;

            float3 tangent_normal;
            float3 raw_tangent_normal;
            if ((material.flags & MATERIAL_SSBUMP) != 0)
            {
                bump_weights = bump;
                tangent_normal = normalize(bump.x * kBumpBasis[0] + bump.y * kBumpBasis[1] + bump.z * kBumpBasis[2]);
                raw_tangent_normal = tangent_normal;
            }
            else
            {
                raw_tangent_normal = bump * 2.0f - 1.0f;
                tangent_normal = normalize(raw_tangent_normal);
                bump_weights = saturate(float3(dot(tangent_normal, kBumpBasis[0]), dot(tangent_normal, kBumpBasis[1]),
                    dot(tangent_normal, kBumpBasis[2])));
                bump_weights *= bump_weights;
                if (material.detail_mode == 10 && material.detail_texture_id != 0)
                    bump_weights *= 2.0f * detail.rgb;
                bump_weights /= max(dot(bump_weights, float3(1, 1, 1)), 1e-5f);
            }

            float2 bump_x = float2(dot(material.bump_transform[0].xy, uv_x), dot(material.bump_transform[1].xy, uv_x));
            float2 bump_y = float2(dot(material.bump_transform[0].xy, uv_y), dot(material.bump_transform[1].xy, uv_y));
            float3 tangent;
            float3 bitangent;
            bool has_frame;
            [branch]
            if (input.tangent.w != 0.0f)
            {
                // VertexLitGeneric bump: studiomdl's tangent S is not always orthogonal to the
                // normal, and the binormal is cross(N, S) * w (vertexlit_and_unlit_generic_bump_ps2x).
                tangent = input.tangent.xyz;
                bitangent = cross(input.normal, tangent) * input.tangent.w;
                has_frame = true;
            }
            else
            {
                has_frame = BuildTangentFrame(normal, position_x, position_y, bump_x, bump_y, tangent, bitangent);
            }
            if (has_frame)
            {
                envmap_normal = tangent * raw_tangent_normal.x + bitangent * raw_tangent_normal.y
                    + input.normal * raw_tangent_normal.z;
                normal = normalize(tangent * tangent_normal.x + bitangent * tangent_normal.y + normal * tangent_normal.z);
            }
        }

        [branch]
        if (input.lighting_kind == 0)
        {
            FaceLightmap face = g_face_lightmaps[input.lightmap_index];
            bool bumped = use_bump && (material.flags & MATERIAL_NO_DIFFUSE_BUMP) == 0;
            float depth = SunDepth(input.world_position);
            float baked = 1;
            if (g_shadow_light_count && input.lightmap_index != 0 && !s_reflection_hit)
                baked = g_sun_shadow_mode == SUN_SHADOWS_RT ? (s_opaque_pixel ? 0 : 1) : BakedSunWeight(depth);
            [branch] if (baked < 1)
            {
                lighting = ReadBakedLight(g_no_sun,input.lightmap_texcoord,face,bump_weights,bumped);
                Light sun = g_scene_lights[0];
                float cosine = saturate(dot(normal,-sun.direction));
                [branch] if (cosine > 0 && dot(input.normal,-sun.direction) > 0)
                    lighting += sun.radiance * cosine * g_light_styles[0]
                        * (g_sun_shadow_mode == SUN_SHADOWS_RT ? RtSunVisibility()
                            : SunVisibility(input.world_position,plane_normal,depth));
            }
            // Cross-fade the entire result to the original full bake at the
            // last split. This keeps distant interiors shadowed.
            [branch] if (baked > 0)
            {
                float3 full = ReadBakedLight(g_lightmap,input.lightmap_texcoord,face,bump_weights,bumped);
                lighting = baked >= 1 ? full : lerp(lighting,full,baked);
            }
        }
        bool phong = (material.flags & MATERIAL_PHONG) != 0;
        // Bump-mapped and Phong models light per pixel; the rest got their lights per vertex.
        bool const pixel_model_lighting = input.lighting_kind == 2 && (use_bump || phong);
        if (input.lighting_kind != 0)
        {
            lighting = pixel_model_lighting ? SampleAmbientCube(input.ambient_cube_offset, normal) : input.color;
        }

        float far_visibility = 1;
        [branch]
        if (g_shadow_light_count != 0 && input.lighting_kind == 2)
        {
            far_visibility = g_scene_ambient_cubes[input.ambient_cube_offset+1].w;
            lighting += EvaluateShadowedModelLighting(input.world_position, normal, plane_normal, far_visibility);
        }

        [branch]
        if (phong || pixel_model_lighting
            || ((input.lighting_kind == 0 || (input.lighting_kind == 1 && use_bump)) && g_dynamic_light_count != 0))
        {
            float3 to_eye = normalize(g_camera_origin - input.world_position);
            float3 reflection = reflect(-to_eye, normal);
            float exponent = max(material.phong_exponent, 1.0f);
            // C++ only binds the exponent texture when $phongexponent does not override it.
            if (phong && material.phong_exponent_id != 0)
            {
                exponent = 1.0f + 149.0f * SampleMaterial(material.phong_exponent_id, material.base_transform, uv, uv_x, uv_y).r;
            }

            float3 specular = 0.0f;
            if (!s_reflection_hit)
            {
                lighting += EvaluateDynamicLights(input.world_position, normal, reflection, input.lighting_kind,
                    input.lighting_kind == 1 && (material.flags & MATERIAL_HALF_LAMBERT) != 0, phong, exponent, specular);
            }
            if (pixel_model_lighting)
            {
                lighting += EvaluateModelLocalLights(input.ambient_cube_offset, input.world_position, normal,
                    (material.flags & MATERIAL_HALF_LAMBERT) != 0, phong, reflection, exponent, specular);
            }
            if (phong)
            {
                // Without shadow maps the sun is one of the model's local lights.
                if (input.lighting_kind != 2 || g_shadow_light_count != 0)
                    specular += EvaluateDirectionalPhong(input.world_position, plane_normal, normal, reflection, exponent, far_visibility);
                // skin_ps20b: $invertphongmask only affects the envmap mask, not the specular mask.
                float mask = (material.flags & MATERIAL_PHONG_BASE_ALPHA) != 0 ? base.a : normal_alpha;
                // common_vertexlitgeneric_dx9.h Fresnel(N, V, ranges) uses the squared term.
                float facing = saturate(1.0f - dot(normal, to_eye));
                facing *= facing;
                float fresnel = facing < 0.5f ? lerp(material.phong_fresnel.x, material.phong_fresnel.y, facing * 2.0f)
                    : lerp(material.phong_fresnel.y, material.phong_fresnel.z, facing * 2.0f - 1.0f);
                phong_color = specular * (mask * fresnel * material.phong_boost) * material.phong_tint;
            }
        }

        if ((material.flags & MATERIAL_SELFILLUM) != 0 || material.selfillum_mask_id != 0)
        {
            float selfillum = base_alpha;
            if (material.selfillum_mask_id != 0)
                selfillum = SampleMaterial(material.selfillum_mask_id, material.base_transform, uv, uv_x, uv_y).r;
            lighting = lerp(lighting, material.selfillum_tint, selfillum);
        }
    }

    float3 modulation = input.modulation.rgb;
    if ((material.flags & MATERIAL_LINEAR_MODULATION) != 0)
        modulation = modulation > 1.0f ? modulation : pow(max(modulation, 0.0f), 2.2f);
    if (g_fullbright == 1)
        lighting = 1.0f;
    float3 tint = material.tint;
    if (g_fullbright == 2)
    {
        tint = 1.0f;
        modulation = 1.0f;
        phong_color = 0.0f;
    }
    float3 color = base.rgb * tint * modulation * lighting + phong_color;
    [branch]
    if ((material.envmap_id != 0 || input.local_cubemap != 0) && g_fullbright != 2)
    {
        float3 vertex_to_eye = g_camera_origin - input.world_position;
        float3 to_eye = normalize(vertex_to_eye);
        float3 direction = reflect(-to_eye, normal);
        float fresnel_cosine = dot(normal, to_eye);
        if (input.lighting_kind == 0)
        {
            // CalcReflectionVectorUnnormalized(worldSpaceNormal, worldVertToEyeVector) as in
            // lightmappedgeneric_ps2_3_x.h, which also takes its Fresnel term from that normal.
            direction = 2.0f * envmap_normal * dot(envmap_normal, vertex_to_eye)
                - vertex_to_eye * dot(envmap_normal, envmap_normal);
            fresnel_cosine = dot(envmap_normal, to_eye);
        }
        s_envmap_direction = direction;
        s_envmap_active = true;
        float4 traced = 0.0f;
        [branch] if (g_rt_reflections != 0 && s_opaque_pixel)
            traced = g_rt_reflection.Load(int3(s_pixel, 0));
        s_traced_reflection = traced;
        float3 reflected = traced.rgb;
        [branch] if (traced.a <= 0.0f)
        {
            if ((material.flags & MATERIAL_ENVMAP_PARALLAX) != 0)
                direction = CorrectReflectionParallax(direction, input.world_position, material);
            reflected = SampleReflection(input.local_cubemap != 0 ? input.local_cubemap : material.envmap_id, direction);
        }
        float3 mask = 1.0f;
        if (material.envmap_mask_id != 0)
            mask = SampleMaterial(material.envmap_mask_id, material.envmap_mask_transform, uv, uv_x, uv_y).rgb;
        if ((material.flags & MATERIAL_ENVMAP_BASE_ALPHA) != 0)
            mask *= 1.0f - base.a;
        if ((material.flags & MATERIAL_ENVMAP_NORMAL_ALPHA) != 0)
            mask *= normal_alpha;
        if ((material.flags & (MATERIAL_PHONG | MATERIAL_INVERT_PHONG_MASK)) == (MATERIAL_PHONG | MATERIAL_INVERT_PHONG_MASK))
            mask = 1.0f - mask;
        reflected *= mask * material.envmap_tint;
        reflected = lerp(reflected, reflected * reflected, material.envmap_contrast);
        float grey = dot(reflected, float3(0.299f, 0.587f, 0.114f));
        reflected = lerp(grey, reflected, material.envmap_saturation);
        float fresnel = lerp(material.fresnel_reflection, 1.0f, pow(1.0f - saturate(fresnel_cosine), 5.0f));
        color += reflected * fresnel;
    }
    if (material.detail_texture_id != 0)
    {
        if (material.detail_mode == 5)
            color += material.detail_factor * detail.rgb;
        else if (material.detail_mode == 6)
        {
            float factor = material.detail_factor;
            float multiplier = factor >= 0.5f ? rcp(factor) : 4.0f * factor;
            float offset = factor >= 0.5f ? 1.0f - multiplier : -0.5f * multiplier;
            color += saturate(multiplier * detail.rgb + offset);
        }
    }
    if (s_reflection_hit)
        return float4(color, 1.0f);
    if (g_rt_reflections == 3 && s_opaque_pixel)
        color = g_rt_reflection.Load(int3(s_pixel, 0)).rgb;
    else if (g_rt_reflections == 2 && s_opaque_pixel)
        color = s_envmap_active ? (s_traced_reflection.a > 0.0f ? s_traced_reflection.rgb : float3(0.25f, 0.0f, 0.25f)) : 0.0f;
    color *= g_linear_tone_scale;
    if (g_fog_mode != 0 && (material.flags & MATERIAL_NO_FOG) == 0)
        color = lerp(color, material.blend == 2 ? 0.0f : SrgbToLinear(g_fog_color), ComputeFogFactor(input.world_position));
    float out_alpha = (material.flags & MATERIAL_OPAQUE_ALPHA) != 0 ? 1.0f : alpha * input.modulation.a;
    // Blended passes render through the sRGB view so blending happens in linear space, as Source's
    // sRGB writes do on DX10-class hardware (CHardwareConfig::UsesSRGBCorrectBlending).
    return float4(translucent_pass ? color : LinearToSrgb(color), out_alpha);
}
