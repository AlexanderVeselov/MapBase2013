// Bloom downsample (Jimenez, "Next Generation Post Processing in Call of Duty: Advanced Warfare",
// SIGGRAPH 2014): 13 bilinear taps over 36 texels. The first pass weights its five boxes by
// 1 / (1 + luma) (Karis average), so single very bright pixels do not flicker.

Texture2D<float4> g_source : register(t0);
RWTexture2D<float4> g_output : register(u1);
SamplerState g_linear_clamp : register(s2);

cbuffer g_RootConstants : register(b1)
{
    float2 g_source_texel; // 1 / source size
    uint g_karis_average;
};

float3 Tap(float2 uv)
{
    float3 color = g_source.SampleLevel(g_linear_clamp, uv, 0.0f).rgb;
    // Guard against fp16 overflow and NaN reaching the whole chain.
    return clamp(color, 0.0f, 32768.0f) * (all(color == color) ? 1.0f : 0.0f);
}

float KarisWeight(float3 color)
{
    return rcp(1.0f + dot(color, float3(0.2126f, 0.7152f, 0.0722f)));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 size;
    g_output.GetDimensions(size.x, size.y);
    if (any(id.xy >= size))
        return;

    float2 uv = (float2(id.xy) + 0.5f) / float2(size);
    float2 t = g_source_texel;
    float3 a = Tap(uv + t * float2(-2, -2));
    float3 b = Tap(uv + t * float2( 0, -2));
    float3 c = Tap(uv + t * float2( 2, -2));
    float3 d = Tap(uv + t * float2(-2,  0));
    float3 e = Tap(uv);
    float3 f = Tap(uv + t * float2( 2,  0));
    float3 g = Tap(uv + t * float2(-2,  2));
    float3 h = Tap(uv + t * float2( 0,  2));
    float3 i = Tap(uv + t * float2( 2,  2));
    float3 j = Tap(uv + t * float2(-1, -1));
    float3 k = Tap(uv + t * float2( 1, -1));
    float3 l = Tap(uv + t * float2(-1,  1));
    float3 m = Tap(uv + t * float2( 1,  1));

    float3 result;
    if (g_karis_average != 0)
    {
        float3 boxes[5] = {
            (j + k + l + m) * 0.25f,
            (a + b + d + e) * 0.25f, (b + c + e + f) * 0.25f,
            (d + e + g + h) * 0.25f, (e + f + h + i) * 0.25f };
        float const box_weights[5] = {0.5f, 0.125f, 0.125f, 0.125f, 0.125f};
        float3 sum = 0.0f;
        float weight_sum = 0.0f;
        [unroll]
        for (int n = 0; n < 5; ++n)
        {
            float w = box_weights[n] * KarisWeight(boxes[n]);
            sum += boxes[n] * w;
            weight_sum += w;
        }
        result = sum / weight_sum;
    }
    else
    {
        result = e * 0.125f + (a + c + g + i) * 0.03125f + (b + d + f + h) * 0.0625f + (j + k + l + m) * 0.125f;
    }
    g_output[id.xy] = float4(result, 1.0f);
}
