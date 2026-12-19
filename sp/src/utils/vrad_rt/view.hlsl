// vrad_rt view: a progressive first-person path tracer over the bake's own scene. Each pixel shows
// what a luxel would compute at the surface its camera ray hits: the direct light of Direct (pass 0)
// and the paths of TracePath (pass 1), with the same geometry, alpha test, textures, light cache
// and sky. The root constants carry the bake's meaning (bake.hlsl), passMode 1 or 5 for the paths;
// the camera comes from b12.
#define VRAD_VIEW
#include "bake.hlsl"

cbuffer ViewConstants : register(b12)
{
    float3 cameraPosition;
    uint frame;             // samples already accumulated, 0 restarts
    float3 cameraForward;
    uint viewMode;          // 0 lit, 1 luxel, 2 direct, 3 indirect, 4 albedo, 5 surfaces
    float3 cameraRight;     // scaled by the tangent of half the horizontal field of view
    float exposure;         // stops
    float3 cameraUp;        // scaled likewise for the vertical field of view
    float pixelAngle;       // angular size of a pixel at the center of the view
    uint2 viewSize;
    uint displayOnly;       // show the accumulated samples again, with a new exposure
    uint cacheView;         // 1: the light at the camera hit from the light cache, 2: unfiltered
};
RWTexture2D<float4> accumulation : register(u10);
RWTexture2D<float4> output : register(u11);
RWTexture2D<float> sceneDepth : register(u13);  // the distance of the pixel center's first hit, for the spheres

uint Hash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352d;
    x ^= x >> 15;
    x *= 0x846ca68b;
    x ^= x >> 16;
    return x;
}

float3 Shade(uint2 pixel, out bool lighting)
{
    lighting = viewMode < 4;
    // The sampler gives each pixel its own scrambled sequence, one sample per frame; the
    // remaining random choices (Russian roulette, cache jitter) take a hash per frame.
    uint scramble = Hash(pixel.x + pixel.y * viewSize.x);
    uint seed = Hash(scramble ^ (frame * 0x9e3779b9u));
    float2 jitter = Sobol2(frame, scramble, 40);
    float2 ndc = (float2(pixel) + jitter) / float2(viewSize) * 2 - 1;
    float3 direction = normalize(cameraForward + ndc.x * cameraRight - ndc.y * cameraUp);
    float t;
    float2 bary;
    uint hit = Trace(cameraPosition, direction, farDistance, t, bary);
    if (hit == miss) return 0;
    Surface surface = surfaces[hit];
    float3 n = surface.normal;
    float facing = -dot(n, direction);
    if (viewMode == 5)
    {
        // What a path does at this surface: sky (blue), solid nodraw that absorbs it (magenta),
        // a back face that ends it (red), alpha-tested (green tint) or an ordinary diffuse face.
        if (surface.sky) return float3(0.3, 0.55, 1);
        if (surface.material == 0) return float3(1, 0, 1);
        if (facing <= 0) return float3(0.8, 0, 0);
        float3 albedo = saturate(BaseColor(surface, materials[surface.material], bary, 0).rgb);
        float3 shade = albedo * (0.35 + 0.65 * facing);
        return hit >= opaqueCount ? lerp(shade, float3(0, 1, 0), 0.4) : shade;
    }
    if (surface.sky)
    {
        if (viewMode == 4) return float3(0.3, 0.55, 1);
        // The sky radiance in irradiance units: what an unoccluded white surface would receive.
        return viewMode == 3 || !PassesSkybox(cameraPosition, direction, 0) ? 0 : skyIrradiance / 255;
    }
    if (surface.material == 0 || facing <= 0) return 0;
    float footprint = t * surface.uvDensity * pixelAngle / max(0.1, facing);
    float3 albedo = saturate(BaseColor(surface, materials[surface.material], bary, footprint).rgb);
    if (viewMode == 4) return albedo;
    // A luxel at the hit: the same offset along the normal, one stratum of the sky estimate and
    // one cosine path per frame.
    float3 p = cameraPosition + direction * t + n * bias;
    // With the final gather, the cache holds the luxels' whole light: show it in place of the luxel.
    CacheEntry entry;
    if ((cacheView & 1) && passMode == 5 && viewMode <= 1
        && CachedLight(p, n, seed ^ 0x1f83d9ab, entry, (cacheView & 2) == 0))
        return (viewMode == 0 ? albedo * entry.full : entry.full) / 255;
    float3 light = 0;
    if (viewMode != 3)
    {
        Lighting direct = Direct(p, n, n, scramble, 1, 0, frame);
        // The cache holds the lights and the sun, as a path vertex reads them; the sky stays
        // traced. Where the cache has no cell, the light is traced, as at a path vertex.
        float3 cached;
        if ((cacheView & 1) && CachedDirect(p, n, seed ^ 0x1f83d9ab, cached, (cacheView & 2) == 0))
            light += cached + direct.sky;
        else
            light += direct.local + direct.environment;
    }
    if (viewMode != 2)
    {
        float3 d = CosineDirection(n, Sobol2(frame, scramble, 1));
        light += TracePath(p, d, 1, Hash(seed ^ 0x9b05688c), 0, false, frame, scramble);
    }
    return (viewMode == 0 ? albedo * light : light) / 255;
}

float3 LinearToSrgb(float3 c)
{
    return lerp(c * 12.92, 1.055 * pow(c, 1 / 2.4) - 0.055, step(0.0031308, c));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= viewSize)) return;
    bool lighting = viewMode < 4;
    float4 sum = accumulation[id.xy];
    if (!displayOnly && frame == 0)
    {
        float2 ndc = (float2(id.xy) + 0.5) / float2(viewSize) * 2 - 1;
        float3 direction = normalize(cameraForward + ndc.x * cameraRight - ndc.y * cameraUp);
        float t;
        float2 bary;
        sceneDepth[id.xy] = Trace(cameraPosition, direction, farDistance, t, bary) == miss ? 1e30 : t;
    }
    if (!displayOnly)
    {
        float3 color = Shade(id.xy, lighting);
        if (any(!isfinite(color))) color = 0;
        sum = frame ? sum + float4(color, 1) : float4(color, 1);
        accumulation[id.xy] = sum;
    }
    float3 mean = sum.rgb / sum.w * (lighting ? exp2(exposure) : 1);
    output[id.xy] = float4(LinearToSrgb(saturate(mean)), 1);
}
