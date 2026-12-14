#define RN_SURFACE_COMPUTE
#include "render_surface.hlsli"

RWStructuredBuffer<float2> results : register(u0);

[numthreads(8, 1, 1)]
void main(uint id : SV_GroupIndex)
{
    if (id < 3)
    {
        const float2 distances[3] = {float2(1, 25), float2(81, 100), float2(0, 0.01f)};
        float2 d = distances[id];
        results[id] = float2(WorldLightFalloff(d.x, 100, 1.0f / 256),
            WorldLightFalloff(d.y, 100, 1.0f / 256));
    }
    else if (id == 3)
        results[id] = float2(UnderwaterFraction(5, -15, 0), UnderwaterFraction(-15, 5, 0));
    else if (id == 4)
        results[id] = float2(UnderwaterFraction(-1, -1, 0), UnderwaterFraction(5, 5, 0));
    else if (id == 5)
        results[id] = SunProjections(float3(0, 0, 1)).xy;
    else if (id == 6)
    {
        float4 p = SunProjections(float3(0, 0, 1));
        float3 samples[4] = {p.xxx, p.yyy, p.zzz, p.www};
        PackLdrLightmap(samples, true);
        results[id] = float2(samples[0].r, samples[1].r);
    }
    else
        results[id] = SunProjections(float3(1, 0, 0)).yz;
}
