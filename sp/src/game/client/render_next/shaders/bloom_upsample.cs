// Bloom upsample (Jimenez 2014): a 3x3 tent filter over the next smaller mip, added to this mip.
// Each mip then holds its own blur plus all wider ones.

Texture2D<float4> g_lower : register(t0);
RWTexture2D<float4> g_output : register(u1);
SamplerState g_linear_clamp : register(s2);

cbuffer g_RootConstants : register(b1)
{
    float2 g_lower_texel; // 1 / lower mip size
    float g_radius;       // filter radius in lower mip texels
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 size;
    g_output.GetDimensions(size.x, size.y);
    if (any(id.xy >= size))
        return;

    float2 uv = (float2(id.xy) + 0.5f) / float2(size);
    float2 t = g_lower_texel * g_radius;
    float3 sum = g_lower.SampleLevel(g_linear_clamp, uv, 0.0f).rgb * 4.0f;
    sum += (g_lower.SampleLevel(g_linear_clamp, uv + float2(-t.x, 0), 0.0f).rgb
        + g_lower.SampleLevel(g_linear_clamp, uv + float2(t.x, 0), 0.0f).rgb
        + g_lower.SampleLevel(g_linear_clamp, uv + float2(0, -t.y), 0.0f).rgb
        + g_lower.SampleLevel(g_linear_clamp, uv + float2(0, t.y), 0.0f).rgb) * 2.0f;
    sum += g_lower.SampleLevel(g_linear_clamp, uv + float2(-t.x, -t.y), 0.0f).rgb
        + g_lower.SampleLevel(g_linear_clamp, uv + float2(t.x, -t.y), 0.0f).rgb
        + g_lower.SampleLevel(g_linear_clamp, uv + float2(-t.x, t.y), 0.0f).rgb
        + g_lower.SampleLevel(g_linear_clamp, uv + float2(t.x, t.y), 0.0f).rgb;
    g_output[id.xy] = float4(g_output[id.xy].rgb + sum / 16.0f, 1.0f);
}
