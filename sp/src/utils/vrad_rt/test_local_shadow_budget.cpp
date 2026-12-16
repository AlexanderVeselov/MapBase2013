#include "tasks/shadows/local_shadow_budget.h"

int main()
{
    using namespace local_shadows;
    std::vector<float> fade(5);
    auto frame = [&](float other, unsigned budget) {
        std::vector<Candidate> lights{{1,6,1.f}, {2,6,other}, {3,1,.6f}, {4,1,.7f}};
        Schedule(lights,fade,budget,.5f);
        return (fade[1]>0)*6 + (fade[2]>0)*6 + (fade[3]>0) + (fade[4]>0);
    };
    if (frame(1,7) != 7 || !fade[1] || !fade[4]) return 1; // deterministic ties
    if (frame(1.2f,7) != 7 || fade[1] != 1 || fade[2]) return 2; // hysteresis
    if (frame(2,7) != 7 || fade[1] != .5f || fade[2]) return 3; // no half-resident cube
    if (frame(2,7) != 7 || fade[1] || fade[2] != .5f) return 4;
    if (frame(2,6) != 6 || !fade[2] || fade[4]) return 5;
    std::vector<Candidate> gone{{2,6,0}};
    Schedule(gone,fade,6,1);
    if (fade[2]) return 6;
    return 0;
}
