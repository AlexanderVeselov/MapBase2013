#pragma once

#include <cstdint>

// RenderSettings::hitch_ms: CPU time of the RenderNext frame sections, reported
// when a frame takes longer than the threshold.
namespace frame_timing
{
bool Enabled();
void Add(char const* section, double seconds);
// threshold_ms: report a frame longer than this (0: off), from RenderSettings::hitch_ms.
void BeginFrame(float threshold_ms, uint32_t frame_index);

struct Scope
{
    char const* section;
    double start;
    explicit Scope(char const* name);
    ~Scope();
};
}
