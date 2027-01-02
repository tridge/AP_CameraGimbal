#include "encoder_attitude.h"

#include <assert.h>
#include <initializer_list>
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

using Mode = Observer::Mode;
constexpr Vector UP{0, 0, 1};

static void standalone()
{
    Observer a;
    // No valid tilt during startup in free fall or with an uninitialised IMU.
    assert(a.integrate(0, {}, {}));
    assert(!a.valid());
    assert(a.integrate(1000, {}, {NAN,0,1}));
    assert(!a.valid());
    assert(a.integrate(2000, {}, {0,0,1.5f}));
    assert(!a.valid());
    const float r = 0.32f, p = -0.79f;
    const Vector tilted{-sinf(r), cosf(r)*sinf(p), cosf(r)*cosf(p)};
    assert(a.integrate(3000, {}, tilted));
    assert(a.valid() && a.mode() == Mode::STANDALONE);
    close_to(a.attitude().roll_rad, r);
    close_to(a.attitude().pitch_rad, p);
    close_to(a.attitude().yaw_rad, 0);
    for (const Vector v : {Vector{1,0,0}, Vector{-1,0,0}, Vector{0,0,-1}}) {
        a.reset();
        assert(a.integrate(0, {}, v) && a.valid());
        const Vector z = a.rotation().row[2];
        close_to(z.x, v.x);
        close_to(z.z, v.z);
    }
    a.reset();
    for (unsigned i = 0; i <= 150000; i++) {
        assert(a.integrate(i*1000ULL, {0.01f,-0.015f,0}, UP));
        assert(a.valid() && a.mode() == Mode::STANDALONE);
    }
    close_to(a.bias_rad_s().x, 0.01f, 2e-5f);
    close_to(a.bias_rad_s().y, -0.015f, 2e-5f);
    close_to(a.attitude().roll_rad, 0, 2e-5f);
    a.reset();
    for (unsigned i = 0; i <= 1000; i++) {
        assert(a.integrate(i*1000ULL, {0,0,0.15f}, UP));
    }
    close_to(a.attitude().yaw_rad, 0.15f, 1e-5f);
    close_to(a.bias_rad_s().z, 0);
    for (unsigned i = 1; i <= 301; i++) {
        assert(a.integrate(1000000 + i*1000, {}, {2,0,1}));
        assert(a.valid() == (i <= 300));
    }
}

// The same vehicle stream drives both mechanisms. Interrupt each reference
// independently and require a continuous attitude when it recovers.
static void transitions(bool mt11)
{
    Observer a;
    const unsigned hz = mt11 ? 3200 : 4000;
    for (unsigned i = 0; i <= hz*6; i++) {
        const uint64_t us = 1000000ULL*i/hz;
        const Vector before = a.bias_rad_s();
        const float yaw = a.attitude().yaw_rad;
        assert(a.integrate(us, {0,0,0.01f}, UP));
        if (i % (hz/20) == 0) {
            if (us >= 1000000 && (us <= 3000000 || us >= 4000000)) {
                const float j[] = {0,0,0.4f};
                if (mt11) {
                    assert(a.update_mt11(us, ZERO, {0.5181882381f,0,j[2]}, 1));
                } else {
                    assert(a.update_a8(us, LEVEL, j, false));
                }
            }
            if (us >= 1500000 && (us <= 2000000 || us >= 2600000)) {
                assert(a.update_velocity_ned(us, {}));
            }
        }
        assert(a.valid());
        const bool fc = us >= 1000000 && (us <= 3300000 || us >= 4000000);
        const bool nav = (us > 1550000 && us <= 2300000) || (us > 2650000 && (us < 4000000 || us > 4050000));
        assert(a.mode() == (!fc ? Mode::STANDALONE : nav ? Mode::NAVIGATION_AIDED : Mode::ATTITUDE_AIDED));
        assert(fabsf(a.attitude().yaw_rad - yaw) < 0.55f/hz);
        assert(fabsf(a.bias_rad_s().z - before.z) < 0.011f/hz);
    }
    close_to(a.attitude().yaw_rad, 0.4f, 0.02f);
    a.reset();
    assert(!a.valid() && a.mode() == Mode::STANDALONE);
}

// At a heading of +90 degrees the camera looks east. Positive north
// acceleration is to its left. Include downward acceleration as well.
static void navigation()
{
    Observer a;
    const float q[] = {0.70710678f,0,0,0.70710678f};
    for (unsigned i = 0; i <= 10000; i++) {
        const uint64_t us = i*1000ULL;
        assert(a.integrate(us, {}, {-0.3f,0.1f,0.8f}));
        if (i % 100 == 0) {
            assert(a.update_a8(us, q, ZERO, false));
            const float v = 9.80665f * (0.001f*i);
            assert(a.update_velocity_ned(us, {0.3f*v,0.1f*v,0.2f*v}));
            assert(!a.update_velocity_ned(us, {}));
        }
        if (i > 100) {
            assert(a.mode() == Mode::NAVIGATION_AIDED);
        }
    }
    close_to(a.attitude().roll_rad, 0, 1e-5f);
    close_to(a.attitude().pitch_rad, 0, 1e-5f);
    assert(!a.update_velocity_ned(10000001, {}));
    assert(!a.update_velocity_ned(9999999, {}));
    assert(a.integrate(10001000, {}, {NAN,0,0}));
    assert(a.mode() == Mode::ATTITUDE_AIDED);
    assert(!a.update_velocity_ned(10001000, {})); // too close
    assert(a.integrate(10050000, {}, {0,0,1}));
    assert(a.mode() == Mode::ATTITUDE_AIDED); // incomplete history after bad IMU sample
    assert(!a.update_velocity_ned(10050000, {NAN,0,0}));
    assert(!a.update_velocity_ned(10050000, {100,0,0})); // velocity discontinuity
    assert(!a.update_velocity_ned(10050000, {100,0,0})); // repeated jump
    assert(!a.update_velocity_ned(10040000, {})); // out of order after jump
    assert(a.integrate(10100000, {}, UP));
    assert(a.update_velocity_ned(10100000, {}));
    assert(a.integrate(10150000, {}, UP));
    assert(a.mode() == Mode::ATTITUDE_AIDED);
    assert(a.update_velocity_ned(10150000, {}));
    assert(a.integrate(10200000, {}, UP));
    assert(a.mode() == Mode::NAVIGATION_AIDED);
    // A plausible velocity change implies 0.2 g horizontal acceleration
    // while the IMU is at rest. Magnitude alone would pass this case.
    assert(a.update_velocity_ned(10200000, {0.098f,0,0}));
    assert(a.integrate(10201000, {}, UP));
    assert(a.mode() == Mode::ATTITUDE_AIDED);
}

// After learning bias on all three axes, drop both feeds. The yaw
// component is unobservable now, so preserve the previous estimate.
static void retain_bias()
{
    const Vector bias{0,0,0.02f};
    Observer a;
    for (unsigned i = 0; i <= 160000; i++) {
        const uint64_t t = 1000ULL*i;
        assert(a.integrate(t, bias, UP));
        if (i % 100 == 0 && i <= 150000) {
            assert(a.update_a8(t, LEVEL, ZERO, false));
            assert(a.update_velocity_ned(t, {}));
        }
    }
    assert(a.valid() && a.mode() == Mode::STANDALONE);
    close_to(a.bias_rad_s().z, bias.z, 5e-5f);
    const float yaw = a.attitude().yaw_rad;
    close_to(yaw, 0, 0.001f);
    const float j[] = {0,0,1};
    assert(a.update_a8(160000000, LEVEL, j, false));
    close_to(a.bias_rad_s().z, bias.z, 5e-5f);
    close_to(a.attitude().yaw_rad, yaw);
}

// Constant 0.25 g acceleration looks like a 14 degree tilt to an
// unaided observer. Velocity aiding should also correct an attitude
// observation with a small steady error in the joint zero.
static void acceleration()
{
    Observer imu, attitude, nav;
    const Vector force{0,0.25f,1};
    const float j[] = {0,0.03f,0};
    for (unsigned i = 0; i <= 8000; i++) {
        const uint64_t t = 1000ULL*i;
        for (auto *a : {&imu, &attitude, &nav}) {
            assert(a->integrate(t, {}, force));
        }
        if (i % 100 == 0) {
            assert(attitude.update_a8(t, LEVEL, j, false));
            assert(nav.update_a8(t, LEVEL, j, false));
            assert(nav.update_velocity_ned(t, {0.25f*9.80665f*(0.001f*i),0,0}));
        }
    }
    close_to(imu.attitude().pitch_rad, atanf(0.25f));
    close_to(attitude.attitude().pitch_rad, j[1]);
    assert(nav.mode() == Mode::NAVIGATION_AIDED);
    assert(fabsf(nav.attitude().pitch_rad) < 0.5f*j[1]);
}

static void recover_heading()
{
    Observer a;
    const float j[] = {0,0,3.14159265f};
    assert(a.integrate(0, {}, UP));
    float prev = 0;
    for (unsigned i = 1; i <= 15000; i++) {
        assert(a.integrate(1000ULL*i, {}, UP));
        if (i % 50 == 0) {
            assert(a.update_a8(1000ULL*i, LEVEL, j, false));
        }
        const float yaw = a.attitude().yaw_rad;
        assert(fabsf(remainderf(yaw-prev, 6.2831853f)) < 0.00051f);
        prev = yaw;
    }
    close_to(fabsf(prev), 3.14159265f, 0.01f);
    assert(fabsf(a.bias_rad_s().z) < 0.001f);
}

static void delay_prediction()
{
    Observer a;
    const Vector omega{0.2f,0.5f,-0.7f};
    assert(a.integrate(200000, {}, UP));
    assert(!a.update_a8(0, LEVEL, ZERO, false, &omega));
    Vector bad{NAN,0,0};
    assert(!a.update_a8(100000, LEVEL, ZERO, false, &bad));
    bad = {0,0,11};
    assert(!a.update_a8(100000, LEVEL, ZERO, false, &bad));
    const float j[] = {-0.2f,0.7f,1.1f};
    assert(a.update_a8(100000, LEVEL, j, true, &omega));
    // Exact quaternion at the joint epoch for the same body rotation.
    Observer b;
    const float n = sqrtf(0.78f), k = sinf(n*0.05f)/n;
    const float q[] = {cosf(n*0.05f),0.2f*k,0.5f*k,-0.7f*k};
    assert(b.integrate(200000, {}));
    assert(b.update_a8(200000, q, j, true));
    for (int i = 0; i < 3; i++) {
        const Vector u = a.rotation().row[i], v = b.rotation().row[i];
        close_to(u.x, v.x);
        close_to(u.y, v.y);
        close_to(u.z, v.z);
    }
    const Vector yaw_rate{0,0,1};
    a.reset();
    assert(a.integrate(100000, {}));
    assert(a.update_mt11(0, ZERO, {0.5181882381f,0,0.1f}, 1, &yaw_rate));
    close_to(a.attitude().yaw_rad, 0);
}

int main(int argc, char **)
{
    if (argc > 1) {
        python_trace(true);
        return 0;
    }
    a8_geometry();
    mt11_geometry();
    dropout();
    standalone();
    transitions(false);
    transitions(true);
    navigation();
    retain_bias();
    acceleration();
    recover_heading();
    delay_prediction();
    bias_test(1000);
    bias_test(3200);
    bias_test(4000);
    turning(3200);
    turning(4000);
    python_trace(false);
}
