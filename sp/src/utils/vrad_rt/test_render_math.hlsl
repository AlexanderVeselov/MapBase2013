#define RN_SURFACE_COMPUTE
#include "render_surface.hlsli"
#include "vrad_light.hlsli"

RWStructuredBuffer<float2> results : register(u0);

[numthreads(12, 1, 1)]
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
        results[id] = float2(WaterFogFactor(-10, 0, 10, 100, 0.01f), WaterFogFactor(-30, 0, 10, 100, 0.01f));
    else if (id == 4)
        results[id] = float2(WaterFogFactor(5, 0, 10, 100, 0.1f), WaterFogFactor(-100, 0, 10, 1000, 0.1f));
    else if (id == 5)
        results[id] = SunProjections(float3(0, 0, 1)).xy;
    else if (id == 6)
    {
        float4 p = SunProjections(float3(0, 0, 1));
        float3 samples[4] = {p.xxx, p.yyy, p.zzz, p.www};
        PackLdrLightmap(samples, true);
        results[id] = float2(samples[0].r, samples[1].r);
    }
    else if (id == 7)
        results[id] = SunProjections(float3(1, 0, 0)).yz;
    else if (id == 8)
        results[id] = float2(VradFalloff(1,100,.2,float3(1,2,3),0,0,0,0),
            VradFalloff(1,.25,.5,float3(1,2,3),0,0,0,0));
    else if (id == 9)
        results[id] = float2(VradFalloff(2,4,.75,float3(0,0,1),1,.5,2,0),
            VradFalloff(2,4,.75,float3(0,0,1),1,.5,0,0));
    else if (id == 10)
        results[id] = float2(VradFalloff(0,.25,.4,0,0,0,0,0),
            VradFalloff(2,4,.5,float3(0,0,1),.5,.5,1,0));
    else
        results[id] = float2(VradFalloff(1,100,0,float3(0,1,0),0,0,0,float3(5,15,5)),
            VradFalloff(1,225,0,float3(0,1,0),0,0,0,float3(5,15,5)));
}
