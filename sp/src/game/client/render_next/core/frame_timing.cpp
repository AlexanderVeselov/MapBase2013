#include "frame_timing.h"
#include "log.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace frame_timing
{
namespace
{
std::vector<std::pair<char const*, double>> g_sections;
double g_frame_start = 0;
float g_threshold_ms = 0;

double Now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
bool Enabled() { return g_threshold_ms > 0; }
void Add(char const* section, double seconds)
{
    if (Enabled())
        g_sections.emplace_back(section, seconds);
}
Scope::Scope(char const* name) : section(name), start(Enabled() ? Now() : 0) {}
Scope::~Scope()
{
    if (start > 0)
        Add(section, Now() - start);
}

// Called at the start of each RenderNext view: reports the previous frame.
void BeginFrame(float threshold_ms, uint32_t frame_index)
{
    double now = Now();
    if (threshold_ms > 0 && g_frame_start > 0 && (now - g_frame_start) * 1000 > threshold_ms)
    {
        double inside = 0;
        std::string text;
        char buffer[96];
        for (auto const& [name, seconds] : g_sections)
        {
            if (seconds * 1000 < .5)
                continue;
            std::snprintf(buffer, sizeof(buffer), " %s %.1f", name, seconds * 1000);
            text += buffer;
        }
        for (auto const& [name, seconds] : g_sections)
            if (name[0] == '#') inside += seconds;
        rn::Log(rn::LogLevel::kInfo, "RenderNext hitch: frame %u, %.1f ms (RenderView %.1f ms):%s\n", frame_index,
            (now - g_frame_start) * 1000, inside * 1000, text.c_str());
    }
    g_sections.clear();
    g_frame_start = now;
    g_threshold_ms = threshold_ms;
}
}
