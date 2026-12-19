// vrad_rt view: the irradiance of a leaf ambient sample's cube in the direction of the sphere's
// normal, as the engine evaluates it (sum of the squared normal's components times the sides).
#include "probes.hlsli"

Texture2D<float> sceneDepth : register(t3);  // distance of the camera ray's first hit, per pixel

struct Input
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    float3 normal : TEXCOORD1;
    nointerpolation uint probe : TEXCOORD2;
};

float3 LinearToSrgb(float3 c)
{
    return lerp(c * 12.92, 1.055 * pow(c, 1 / 2.4) - 0.055, step(0.0031308, c));
}

float4 main(Input i) : SV_Target0
{
    if (length(i.world - cameraPosition) > sceneDepth[uint2(i.position.xy)])
        discard;
    float3 n = normalize(i.normal);
    float3 sq = n * n;
    Probe p = probes[i.probe];
    float3 light = sq.x * (n.x >= 0 ? p.cube[0] : p.cube[1]) + sq.y * (n.y >= 0 ? p.cube[2] : p.cube[3])
        + sq.z * (n.z >= 0 ? p.cube[4] : p.cube[5]);
    return float4(LinearToSrgb(saturate(light * exp2(exposure))), 1);
}
