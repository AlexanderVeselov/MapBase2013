// vrad_rt view: the leaf ambient samples as spheres over the path traced image. One instance per
// sample; the vertices of a unit icosphere come from a buffer, as a triangle list.
#include "probes.hlsli"

struct Output
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    float3 normal : TEXCOORD1;
    nointerpolation uint probe : TEXCOORD2;
};

Output main(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    Output o;
    float3 n = sphere[vertex];
    o.probe = firstProbe + instance;
    o.world = probes[o.probe].position + n * radius;
    o.normal = n;
    // The camera of view.hlsl: a pixel's ray is forward + x right - y up, x and y in [-1, 1]
    // across the image. Depth from 1 unit to infinity.
    float3 rel = o.world - cameraPosition;
    float w = dot(rel, cameraForward);
    o.position = float4(dot(rel, cameraRight) / dot(cameraRight, cameraRight),
        dot(rel, cameraUp) / dot(cameraUp, cameraUp), w - 1, w);
    return o;
}
