#include "camera_app/optical_flow.h"
#include <cassert>
#include <cmath>
#include <cstdio>

static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

int main()
{
    // Flying forward moves the ground down the image of a camera facing forward.
    // Yawed 90 degrees right, the camera sees that motion as moving right.
    float x = 1, y = 0;
    ca_flow_unyaw(x, y, float(M_PI / 2));
    assert(near(x, 0) && near(y, 1));
    x = -1; y = 0;
    ca_flow_unyaw(x, y, float(-M_PI / 2));
    assert(near(x, 0) && near(y, 1));
    x = 3; y = -4;
    ca_flow_unyaw(x, y, 0);
    assert(x == 3 && y == -4);

    assert(near(ca_flow_tilt_rad(float(-M_PI / 2)), 0));
    assert(near(ca_flow_tilt_rad(0), float(M_PI / 2)));
    assert(near(ca_flow_focal_px(1000, 90), 500));
    assert(ca_flow_focal_px(1000, 180) == 0 && ca_flow_focal_px(0, 90) == 0);
    assert(near(ca_flow_rate(500, 500, .5f), float(M_PI / 2)));
    puts("optical flow helper tests passed");
}
