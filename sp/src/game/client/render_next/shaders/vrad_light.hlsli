// GatherSampleStandardLightSSE (utils/vrad/lightmap.cpp), before the
// receiver cosine. WORLDLIGHTS intensity already contains VRAD's /255.
// fade = (start, end, cap). _distance is NOT a hard cut in this path.
// Models take the material light Source makes of it instead (WorldLightToMaterialLight,
// common_vs_fxc.h VertexAttenInternal): no cone cosine, so a surface is a 90 degree step
// and a spotlight only fades through its fringe.
float VradFalloff(uint type, float distance2, float cone, float3 attenuation,
    float inner, float outer, float exponent, float3 fade, bool model = false)
{
    if (distance2 <= 1.e-8) return 0;
    if (type == 0) return (model ? (cone > 0 ? 1 : 0) : max(cone, 0)) / distance2;
    float d = max(1.0, sqrt(distance2));
    float r = fade.z > 0 ? min(d, fade.z) : d;
    float denom = dot(attenuation, float3(1,r,r*r));
    float intensity = denom > 0 ? rcp(denom) : 0;
    if (type == 2)
    {
        if (cone <= outer) return 0;
        if (!model)
            intensity *= cone;
        if (cone < inner)
        {
            float t = saturate((cone - outer) / (inner - outer));
            intensity *= exponent > 0 && exponent != 1 ? pow(t, exponent) : t;
        }
    }
    if (fade.y > fade.x)
    {
        float t = saturate((fade.y - d) / (fade.y - fade.x));
        intensity *= t*t*t * (t*(t*6 - 15) + 10);
    }
    return intensity;
}

// RenderNext evaluates the direct light of a style-zero local source per
// pixel only near it, where props can shadow it visibly. The radius is where
// the unshadowed falloff drops to kVradRuntimeThreshold (lightmap units), at
// most kVradRuntimeMaxRadius. VradRuntimeWeight goes from 1 at half the radius
// to 0 at the radius, and vrad_rt bakes the remaining 1 - weight into the
// BounceSky layer, so runtime and baked parts always sum to the full light.
// Emissive surfaces (type 0) have no runtime radius: vrad_rt bakes all of their
// light, with its static shadows, into BounceSky.
// rtlight::RuntimeRadius (rt_lightmaps.h) mirrors this for CPU culling.
static const float kVradRuntimeThreshold = 1.0 / 256;
static const float kVradRuntimeMaxRadius = 4096;

float VradRuntimeRadius(uint type, float peak, float3 attenuation, float3 fade)
{
    if (type == 0)
        return 0;
    float target = peak / kVradRuntimeThreshold;
    float radius = kVradRuntimeMaxRadius;
    float c = attenuation.x, l = attenuation.y, q = attenuation.z;
    bool capped = fade.z > 0 && dot(attenuation, float3(1, fade.z, fade.z*fade.z)) < target;
    if (!capped && q > 0)
        radius = (sqrt(max(l*l - 4*q*(c - target), 0)) - l) / (2*q);
    else if (!capped && l > 0)
        radius = (target - c) / l;
    if (fade.y > fade.x)
        radius = min(radius, fade.y);
    return clamp(radius, 1, kVradRuntimeMaxRadius);
}

float VradRuntimeWeight(float distance, float radius)
{
    return radius > 0 ? 1 - smoothstep(.5 * radius, radius, distance) : 0;
}

// Static cubemap axes: +X, -X, +Y, -Y, +Z, -Z, with cyclic U and V.
float3 VradCubeRay(uint face, float2 uv)
{
    float3 v = float3((face & 1) ? -1 : 1, uv);
    return face < 2 ? v : face < 4 ? v.zxy : v.yzx;
}
