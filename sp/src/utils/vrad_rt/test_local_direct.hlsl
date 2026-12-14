// Run the actual pixel lighting loop with static shadows in a compute harness.
#define RN_SURFACE_COMPUTE
#include "render_surface.hlsli"
static float3 s_local_loss = 0;
#include "local_shadows.hlsli"

StructuredBuffer<float3> positions : register(t16);
RWStructuredBuffer<float3> results : register(u0);

[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint count, stride;
    positions.GetDimensions(count,stride);
    if (id.x >= count) return;
    float3 N = float3(0,0,1);
    float3 sums[4] = {N*0,N*0,N*0,N*0};
    float3 specular = 0;
    AccumulateLocal(positions[id.x],N,N,0,0,false,false,false,false,false,0,1,specular,sums);
    results[id.x] = 255 * sums[0];
}
