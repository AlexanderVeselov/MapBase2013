#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace local_shadows
{
struct Candidate
{
    uint32_t id, cost;
    float priority; // zero for a light outside the candidate volume
    bool wanted = false;
};

// Admission is by importance. Keep the previous winners until their fade
// completes, then spend the remaining space on newcomers in priority order.
// No partial cubes, and changing scores never reorder a resident set in the atlas.
inline void Schedule(std::vector<Candidate>& lights, std::vector<float>& fades, uint32_t budget, float step)
{
    for (auto& light : lights)
    {
        if (fades[light.id] > 0) light.priority *= 1.25f;
    }
    std::sort(lights.begin(), lights.end(), [](Candidate const& a, Candidate const& b) {
        return a.priority == b.priority ? a.id < b.id : a.priority > b.priority;
    });
    uint32_t target = 0;
    for (auto& light : lights)
    {
        light.wanted = light.priority > 0 && target + light.cost <= budget;
        if (light.wanted) target += light.cost;
    }
    uint32_t used = 0;
    for (auto const& light : lights)
    {
        auto& fade = fades[light.id];
        if (fade <= 0) continue;
        fade = std::clamp(fade + (light.wanted ? step : -step), 0.f, 1.f);
        if (used + light.cost > budget) fade = 0; // the user lowered the budget
        if (fade > 0) used += light.cost;
    }
    for (auto const& light : lights)
    {
        if (!light.wanted || fades[light.id] > 0 || used + light.cost > budget) continue;
        fades[light.id] = (std::min)(1.f, step);
        used += light.cost;
    }
}
}
