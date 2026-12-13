#pragma once
#include <cmath>

// The enclosing sphere is rotationally invariant. Compute it from projection
// scales, never from jittered/reprojected corners or a light-space AABB.
namespace sun_csm
{
constexpr int count = 4;
constexpr int resolution = 2048;
constexpr float ends[count] = {256.f, 768.f, 2048.f, 6144.f};
constexpr float depth_span = 65536.f; // covers the projection of the +/-16384 Source world cube

struct Slice
{
    float center;
    float radius;
    float end;
    float fade;
    float Texel() const { return (2.f * radius) / resolution; }
    float Snap(float v) const { return std::floor(v / Texel() + .5f) * Texel(); }
};

inline float Fade(int cascade)
{
    float start = cascade ? ends[cascade-1] : 0.f;
    return ends[cascade] - (ends[cascade]-start) * (cascade == count-1 ? .25f : .16f);
}

inline Slice Fit(int cascade, float tan_x, float tan_y)
{
    // Include all receivers sampled during the preceding cascade's blend.
    float a = cascade ? Fade(cascade-1) : 0.f;
    float b = ends[cascade];
    float slope2 = tan_x*tan_x + tan_y*tan_y;
    float center = .5f*(a+b)*(1.f+slope2);
    if (center > b) center = b;
    float radius = std::sqrt((b-center)*(b-center) + b*b*slope2);
    // Reserve four texels on each edge for projection snapping and the PCF footprint.
    radius = std::ceil(radius * resolution / (resolution-8.f));
    return {center, radius, b, Fade(cascade)};
}
}
