float3 SrgbToLinear(float3 color)
{
    float3 use_linear = step(color, float3(0.04045f, 0.04045f, 0.04045f));
    float3 linear_low = color / 12.92f;
    float3 linear_high = pow((color + 0.055f) / 1.055f, 2.4f);
    return lerp(linear_high, linear_low, use_linear);
}

float3 LinearToSrgb(float3 color)
{
    color = saturate(color);
    float3 use_linear = step(color, float3(0.0031308f, 0.0031308f, 0.0031308f));
    float3 srgb_low = color * 12.92f;
    float3 srgb_high = 1.055f * pow(color, 1.0f / 2.4f) - 0.055f;
    return lerp(srgb_high, srgb_low, use_linear);
}
