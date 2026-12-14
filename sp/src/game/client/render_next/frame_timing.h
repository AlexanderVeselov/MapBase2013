#pragma once

// r_rendernext_hitch_ms: CPU time of the RenderNext frame sections, reported
// when a frame takes longer than the threshold.
namespace frame_timing
{
bool Enabled();
void Add(char const* section, double seconds);
void BeginFrame();

struct Scope
{
    char const* section;
    double start;
    explicit Scope(char const* name);
    ~Scope();
};
}
