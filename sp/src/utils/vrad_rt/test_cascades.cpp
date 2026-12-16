#include "tasks/shadows/sun_cascades.h"
#include <array>
#include <cmath>

int main()
{
    using namespace sun_csm;
    for (float aspect : {1.f, 4.f/3, 16.f/9, 21.f/9, 32.f/9})
    for (float degrees : {20.f, 45.f, 75.f, 90.f, 110.f, 130.f})
    {
        float x = std::tan(degrees * 3.14159265f / 360.f);
        float y = x / aspect;
        float start = 0;
        for (int i = 0; i < count; ++i)
        {
            Slice c = Fit(i,x,y);
            if (!(start < c.fade && c.fade < c.end && c.Texel() > 0)) return 1;
            // Both ends of the slice, including the preceding overlap, must
            // fit for any light orientation plus a half-texel snap and 4x4 PCF.
            for (float depth : {start,c.end})
            {
                float dz = c.center-depth;
                float r = std::sqrt(dz*dz + depth*depth*(x*x+y*y));
                if (r + 2.5f*c.Texel() > c.radius) return 2;
            }
            for (float pos : {-16000.f,-937.5f,0.f,400.f,15000.f})
            {
                float snapped = c.Snap(pos);
                if (std::abs(snapped-pos) > .501f*c.Texel()+.002f) return 3;
                for (float delta : {-.45f,.45f})
                    if (c.Snap(snapped+delta*c.Texel()) != snapped) return 4;
                if (std::abs(c.Snap(snapped+.6f*c.Texel())-snapped-c.Texel()) > .002f) return 5;
            }
            start = c.fade;
        }
    }
    return 0;
}
