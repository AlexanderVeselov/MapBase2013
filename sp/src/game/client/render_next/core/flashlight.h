#pragma once

// The player's projected flashlight, lit by RenderNext in place of the host's additive flashlight passes.
struct Flashlight
{
    float world_to_texture[4][4]; // world to [0,1] texture space and depth (column vectors)
    float origin[3];
    float forward[3], right[3], up[3];
    float tan_half_fov[2];        // horizontal, vertical
    float near_z, far_z;
    float attenuation[3];         // constant, linear, quadratic
    float color[3];
    float shadow_atten;           // shadowed light that remains
    float shadow_filter;          // PCF disk radius in texture space
    bool shadows;
    char texture[260];            // spotlight cookie
};
