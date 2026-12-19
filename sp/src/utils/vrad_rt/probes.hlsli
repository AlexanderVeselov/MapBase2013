// Shared by probes_vs.hlsl and probes_ps.hlsl.
cbuffer ProbeConstants : register(b0)
{
    float3 cameraPosition;
    float radius;
    float3 cameraForward;
    float exposure;         // stops, as the path traced image
    float3 cameraRight;     // scaled as in view.hlsl
    uint firstProbe;        // of the set shown
    float3 cameraUp;
    uint probePadding;
};
struct Probe
{
    float3 position;
    float3 cube[6];         // +x, -x, +y, -y, +z, -z in VRAD's units: the lightmaps' over 255
};
StructuredBuffer<Probe> probes : register(t1);
StructuredBuffer<float3> sphere : register(t2);
