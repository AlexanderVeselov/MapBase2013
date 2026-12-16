#include "cbase.h"
#include "frame_timing.h"

#include <string>
#include <utility>
#include <vector>

static ConVar r_rendernext_hitch_ms("r_rendernext_hitch_ms", "0", 0,
    "Report frames longer than this many milliseconds with the CPU time of each RenderNext section (0: off).");

namespace frame_timing
{
namespace
{
std::vector<std::pair<char const*, double>> g_sections;
double g_frame_start = 0;
}
bool Enabled() { return r_rendernext_hitch_ms.GetFloat() > 0; }
void Add(char const* section, double seconds)
{
    if (Enabled())
        g_sections.emplace_back(section, seconds);
}
Scope::Scope(char const* name) : section(name), start(Enabled() ? Plat_FloatTime() : 0) {}
Scope::~Scope()
{
    if (start > 0)
        Add(section, Plat_FloatTime() - start);
}

// Called at the start of each RenderNext view: reports the previous frame.
void BeginFrame()
{
    double now = Plat_FloatTime();
    float threshold = r_rendernext_hitch_ms.GetFloat();
    if (threshold > 0 && g_frame_start > 0 && (now - g_frame_start) * 1000 > threshold)
    {
        double inside = 0;
        std::string text;
        char buffer[96];
        for (auto const& [name, seconds] : g_sections)
        {
            if (seconds * 1000 < .5)
                continue;
            Q_snprintf(buffer, sizeof(buffer), " %s %.1f", name, seconds * 1000);
            text += buffer;
        }
        for (auto const& [name, seconds] : g_sections)
            if (name[0] == '#') inside += seconds;
        Msg("RenderNext hitch: frame %d, %.1f ms (RenderView %.1f ms):%s\n", gpGlobals->framecount,
            (now - g_frame_start) * 1000, inside * 1000, text.c_str());
    }
    g_sections.clear();
    g_frame_start = now;
}
}
