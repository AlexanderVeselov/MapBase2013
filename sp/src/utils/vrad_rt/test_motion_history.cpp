#include "scene/motion_history.h"

int main()
{
    // Use scalar translations to distinguish transforms and bone palettes.
    MotionHistory<int, int> history;
    int model_a, model_b;
    MotionHistory<int, int>::Key key{7, &model_a, UINT32_MAX, 0, 0};
    auto check = [&](uint32_t slot, int x, unsigned count, int expected)
    {
        int transform = x;
        int bones[] = {x + 1, x + 2};
        history.Update(slot, key, transform, count ? bones : nullptr, count);
        return transform == expected && (!count || bones[0] == expected + 1)
            && (count < 2 || bones[1] == expected + 2);
    };

    history.BeginFrame();
    if (!check(7, 10, 1, 10)) return 1;
    key.handle = 9;
    if (!check(9, 40, 0, 40)) return 2;

    // Reverse the submission order. A rigid object and a skinned one keep
    // their own previous poses, even when their GPU offsets change.
    history.BeginFrame();
    if (!check(9, 45, 0, 40)) return 3;
    key.handle = 7;
    if (!check(7, 18, 1, 10)) return 4;
    history.BeginFrame();
    if (!check(7, 20, 1, 18)) return 5;

    history.BeginFrame();
    key.handle += 1u << 16; // new entity at the same slot
    if (!check(7, 30, 1, 30)) return 6;
    history.BeginFrame();
    key.model = &model_b;
    if (!check(7, 31, 1, 31)) return 7;
    history.BeginFrame();
    if (!check(7, 32, 2, 32)) return 8;
    history.BeginFrame();
    if (!check(7, 33, 2, 32)) return 9;
    history.BeginFrame();
    ++key.interpolation_frame; // teleport
    if (!check(7, 50, 2, 50)) return 10;
    history.BeginFrame();
    key.parent = 11;
    if (!check(7, 60, 2, 60)) return 11;
    history.BeginFrame();
    ++key.attachment;
    if (!check(7, 70, 2, 70)) return 12;
    history.BeginFrame();
    history.BeginFrame(); // absent for one frame
    if (!check(7, 80, 2, 80)) return 13;
    history = {};
    history.BeginFrame();
    if (!check(7, 90, 2, 90)) return 14;
    return 0;
}
