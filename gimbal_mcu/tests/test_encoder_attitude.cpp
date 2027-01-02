#include "encoder_attitude.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

using Observer = Gimbal::Encoder_Attitude;
using Vector = Observer::Vector;

constexpr float LEVEL[] = {1, 0, 0, 0};
constexpr float ZERO[] = {0, 0, 0};
constexpr float DEG = 0.01745329252f;

static void close_to(float actual, float expected, float tolerance = 2.0e-6f)
{
    if (!(fabsf(actual - expected) <= tolerance)) {
        fprintf(stderr, "got %.9g, expected %.9g\n", (double)actual, (double)expected);
        assert(false);
    }
}

static void a8_geometry()
{
    // Pieter's six 3-2-1 vehicle and 3-1-2 encoder examples, FRD/NED degrees.
    const struct { Vector vehicle, joints, camera; } cases[] = {
        {{16,-29,-54}, {0,0,0}, {16,-29,-54}},
        {{0,0,0}, {0,-29,-54}, {0,-29,-54}},
        {{0,0,73}, {0,-29,-54}, {0,-29,19}},
        {{0,0,0}, {16,-29,-54}, {18.151808f,-27.776832f,-62.686943f}},
        {{10,15,165}, {15,24,-123}, {-3.243347f,23.949174f,39.364223f}},
        {{-37,62,-175}, {84,39,12}, {142.790446f,53.089256f,-69.374480f}},
    };
    for (auto &t : cases) {
        const float r = t.vehicle.x * DEG / 2, p = t.vehicle.y * DEG / 2, h = t.vehicle.z * DEG / 2;
        const float cr = cosf(r), sr = sinf(r), cp = cosf(p), sp = sinf(p), ch = cosf(h), sh = sinf(h);
        const float q[] = {cr*cp*ch + sr*sp*sh, sr*cp*ch - cr*sp*sh,
                           cr*sp*ch + sr*cp*sh, cr*cp*sh - sr*sp*ch};
        const float j[] = {t.joints.x * DEG, t.joints.y * DEG, -t.joints.z * DEG};
        Observer a;
        assert(a.integrate(0, {}));
        assert(a.update_a8(0, q, j, false));
        const auto &m = a.rotation().row;
        // Convert RFU/ENU back to FRD/NED and extract conventional Euler.
        close_to(atan2f(-m[2].x, m[2].z), t.camera.x * DEG);
        close_to(asinf(m[2].y), t.camera.y * DEG);
        close_to(atan2f(m[0].y, m[1].y), t.camera.z * DEG);
    }
    Observer a;
    assert(a.integrate(0, {}));
    assert(a.update_a8(0, LEVEL, ZERO, true));
    close_to(a.rotation().row[0].x, -1);
    close_to(a.rotation().row[1].y, 1);
    close_to(a.rotation().row[2].z, -1);
}

static void mt11_geometry()
{
    // Golden radians from MT11 geometry.c forward() with mounting(1..4).
    const float pry[] = {0.3f, -0.4f, 1.7f};
    const Vector joints = {0.83f, 0.23f, -0.48f};
    const Observer::Angles expected[] = {
        {0.034848202f, 0.771050751f, -2.300488710f},
        {0.294330865f, -2.878961802f, 1.973953962f},
        {-0.242770448f, -1.534148455f, 1.304199338f},
        {0.123653106f, 2.206212044f, -1.450056911f},
    };
    for (unsigned mode = 1; mode <= 4; mode++) {
        Observer a;
        assert(a.integrate(0, {}));
        assert(!a.update_mt11(0, pry, joints, 0));
        assert(a.update_mt11(0, pry, joints, mode));
        const auto e = a.attitude();
        close_to(e.roll_rad, expected[mode-1].roll_rad);
        close_to(e.pitch_rad, expected[mode-1].pitch_rad);
        close_to(e.yaw_rad, expected[mode-1].yaw_rad);
    }
}

static void dropout()
{
    Observer a;
    assert(!a.update_a8(0, LEVEL, ZERO, false));
    assert(a.integrate(500000, {}));
    assert(!a.valid());
    const float bad[] = {NAN, 0, 0, 0};
    assert(!a.update_a8(199999, LEVEL, ZERO, false));
    assert(!a.update_a8(500001, LEVEL, ZERO, false));
    assert(!a.update_a8(500000, bad, ZERO, false));
    assert(!a.update_a8(500000, LEVEL, bad, false));
    assert(a.update_a8(500000, LEVEL, ZERO, false));
    for (unsigned i = 1; i <= 300; i++) {
        assert(a.integrate(500000 + 1000*i, {0, 0, 1}));
        assert(!a.update_a8(500000, LEVEL, ZERO, false));
        assert(a.valid());
    }
    close_to(a.attitude().yaw_rad, 0.3f);
    assert(a.integrate(801000, {}));
    assert(!a.valid());
    assert(a.update_a8(801000, LEVEL, ZERO, false));
    close_to(a.attitude().yaw_rad, 0);
    assert(!a.integrate(802000, {0, NAN, 0}));
    assert(!a.valid());
    assert(!a.update_a8(802000, LEVEL, ZERO, false));
    assert(a.integrate(803000, {}));
    assert(a.update_a8(803000, LEVEL, ZERO, false));
    assert(!a.integrate(803000, {}));
    assert(!a.valid());
    a.reset();
    assert(a.integrate(0, {}));
    assert(a.update_a8(0, LEVEL, ZERO, false));
    assert(!a.integrate(100001, {}));
    assert(!a.valid());
}

static void bias_test(unsigned hz)
{
    Observer a;
    const Vector bias = {0.02f, -0.015f, 0.005f};
    for (uint64_t i = 0; i <= hz * 150; i++) {
        const uint64_t us = i * 1000000 / hz;
        assert(a.integrate(us, bias));
        if (i % (hz / 20) == 0) {
            if (hz == 3200) {
                assert(a.update_mt11(us, ZERO, {0.5181882381f, 0, 0}, 1));
            } else {
                assert(a.update_a8(us, LEVEL, ZERO, false));
            }
        }
        assert(a.valid());
    }
    const Vector b = a.bias_rad_s();
    close_to(b.x, bias.x, 5e-5f);
    close_to(b.y, bias.y, 5e-5f);
    close_to(b.z, bias.z, 5e-5f);
    const auto e = a.attitude();
    close_to(e.roll_rad, 0, 2e-4f);
    close_to(e.pitch_rad, 0, 2e-4f);
    close_to(e.yaw_rad, 0, 2e-4f);
}

// Sweep through the yaw wrap repeatedly. The gyro has +0.01 rad/s bias.
// The MT11 tick length alternates between 312 and 313 microseconds.
static void turning(unsigned hz)
{
    Observer a;
    for (uint64_t i = 0; i <= hz * 150; i++) {
        const uint64_t us = i * 1000000 / hz;
        const float yaw = static_cast<float>(remainder(0.6e-6 * us, 6.283185307179586));
        assert(a.integrate(us, {0, 0, 0.61f}));
        if (i % (hz / 20) == 0) {
            if (hz == 3200) {
                assert(a.update_mt11(us, ZERO, {0.5181882381f, 0, yaw}, 1));
            } else {
                const float joints[] = {0, 0, yaw};
                assert(a.update_a8(us, LEVEL, joints, false));
            }
        }
        assert(a.valid());
        if (i > hz * 120) {
            close_to(remainderf(a.attitude().yaw_rad - yaw, 6.2831853f), 0, 0.001f);
        }
    }
    close_to(a.bias_rad_s().z, 0.01f, 5e-5f);
}

static void python_trace(bool emit)
{
    Observer a;
    assert(a.integrate(0, {}));
    assert(a.update_a8(0, LEVEL, ZERO, false));
    for (unsigned i = 1; i <= 200; i++) {
        const uint64_t us = i * 100000;
        assert(a.integrate(us, {0.15f, -0.1f, 0.2f}));
        if (i % 2 == 0) {
            const float j[] = {-0.005f*i, 0.01f*i, 0.018f*i};
            assert(a.update_a8(us, LEVEL, j, false));
        }
        if (emit) {
            for (const Vector &v : a.rotation().row) {
                printf("%.9g %.9g %.9g ", (double)v.x, (double)v.y, (double)v.z);
            }
            const Vector b = a.bias_rad_s();
            printf("%.9g %.9g %.9g\n", (double)b.x, (double)b.y, (double)b.z);
        }
    }
    // Final row 0 and bias from the double precision Python observer.
    const Vector x = a.rotation().row[0], b = a.bias_rad_s();
    close_to(x.x, 0.292597712f);
    close_to(x.y, 0.944413420f);
    close_to(x.z, -0.149899536f);
    close_to(b.x, -0.061733986f);
    close_to(b.y, -0.039712057f);
    close_to(b.z, 0.083419330f);
}

int main(int argc, char **)
{
    a8_geometry();
    mt11_geometry();
    dropout();
    bias_test(1000);
    bias_test(3200);
    bias_test(4000);
    turning(3200);
    turning(4000);
    python_trace(argc > 1);
}
