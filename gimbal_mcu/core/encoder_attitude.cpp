#include "encoder_attitude.h"

#include <math.h>

namespace Gimbal {

namespace {

using Vector = Encoder_Attitude::Vector;
using Rotation = Encoder_Attitude::Rotation;

constexpr float KP = 0.1f;
// Python subtracts 0.001 * error per 100 ms step. Scale by elapsed time.
constexpr float KI = 0.01f;
constexpr float BIAS_LIMIT_RAD_S = 0.25f;
constexpr uint64_t MAX_AGE_US = 300000;
constexpr uint64_t MAX_STEP_US = 100000;

bool finite_vector(Vector a)
{
    return isfinite(a.x) && isfinite(a.y) && isfinite(a.z);
}

Vector add_scaled(Vector a, Vector b, float scale)
{
    return {a.x + scale * b.x, a.y + scale * b.y, a.z + scale * b.z};
}

Vector cross(Vector a, Vector b)
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

float dot(Vector a, Vector b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vector unit(Vector v)
{
    const float k = 1.0f / sqrtf(dot(v, v));
    return {k * v.x, k * v.y, k * v.z};
}

// Same first-order update and symmetric orthogonalisation as rotmat.Matrix3.
// The third row is reconstructed, so only the first two need integrating.
void propagate(Rotation &r, Vector delta)
{
    const Vector a = add_scaled(r.row[0], cross(r.row[0], delta), 1.0f);
    const Vector b = add_scaled(r.row[1], cross(r.row[1], delta), 1.0f);
    const float correction = -0.5f * dot(a, b);
    const Vector x = add_scaled(a, b, correction);
    const Vector y = add_scaled(b, a, correction);
    r = {{unit(x), unit(y), unit(cross(x, y))}};
}

// Postmultiply by rotations about the current X, Y or Z axis.
void rotate(Rotation &r, float Vector::*first, float Vector::*second, float angle)
{
    const float s = sinf(angle), c = cosf(angle);
    for (auto &v : r.row) {
        const float a = v.*first, b = v.*second;
        v.*first = c * a + s * b;
        v.*second = c * b - s * a;
    }
}

void rx(Rotation &r, float angle) { rotate(r, &Vector::y, &Vector::z, angle); }
void ry(Rotation &r, float angle) { rotate(r, &Vector::z, &Vector::x, angle); }
void rz(Rotation &r, float angle) { rotate(r, &Vector::x, &Vector::y, angle); }

float limit_bias(float value)
{
    return fmaxf(-BIAS_LIMIT_RAD_S, fminf(BIAS_LIMIT_RAD_S, value));
}

}  // namespace

bool Encoder_Attitude::integrate(uint64_t now_us, Vector gyro_rad_s)
{
    const uint64_t elapsed = now_us - now_us_;
    const bool bad_time = ticking_ && (now_us <= now_us_ || elapsed > MAX_STEP_US);
    now_us_ = now_us;
    ticking_ = true;
    if (bad_time || !finite_vector(gyro_rad_s)) {
        ticking_ = false;
        valid_ = false;
        return false;
    }
    if (!valid_ || now_us - sample_us_ > MAX_AGE_US) {
        valid_ = false;
        return true;
    }

    const float dt = static_cast<float>(static_cast<uint32_t>(elapsed)) * 1.0e-6f;
    // vex(skew(R^T R_meas)) = half the sum of corresponding row crosses.
    Vector error{};
    for (unsigned i = 0; i < 3; i++) {
        error = add_scaled(error, cross(reference_.row[i], estimate_.row[i]), 0.5f);
    }
    const Vector rate = add_scaled(gyro_rad_s, bias_, -1.0f);
    const Vector delta = {rate.x * dt, rate.y * dt, rate.z * dt};
    // A large step is outside the small-angle update's operating range.
    if (!(dot(delta, delta) <= 0.25f)) {
        ticking_ = false;
        valid_ = false;
        return false;
    }
    propagate(estimate_, add_scaled(delta, error, KP * dt));
    propagate(reference_, delta);
    const Vector b = add_scaled(bias_, error, -KI * dt);
    bias_ = {limit_bias(b.x), limit_bias(b.y), limit_bias(b.z)};
    return true;
}

bool Encoder_Attitude::accept(uint64_t sample_us) const
{
    return ticking_ && sample_us <= now_us_ && now_us_ - sample_us <= MAX_AGE_US &&
           (!observed_ || sample_us > sample_us_);
}

void Encoder_Attitude::observe(uint64_t sample_us, const Rotation &measurement)
{
    reference_ = measurement;
    sample_us_ = sample_us;
    observed_ = true;
    if (!valid_) {
        estimate_ = measurement;
        bias_ = {};
        valid_ = true;
    }
}

bool Encoder_Attitude::update_a8(uint64_t sample_us, const float q[4], const float j[3], bool inverted)
{
    if (!accept(sample_us) || !q || !j || !finite_vector({j[0], j[1], j[2]})) {
        return false;
    }
    // FRD/NED -> RFU/ENU changes both bases by (x,y,z) -> (y,x,-z).
    const float w = q[0], x = q[2], y = q[1], z = -q[3];
    const float norm2 = w*w + x*x + y*y + z*z;
    if (!(norm2 > 0.98f && norm2 < 1.02f)) {
        return false;
    }
    const float k = 2.0f / norm2;
    Rotation r = {{{1.0f - k*(y*y + z*z), k*(x*y - w*z), k*(x*z + w*y)},
                   {k*(x*y + w*z), 1.0f - k*(x*x + z*z), k*(y*z - w*x)},
                   {k*(x*z - w*y), k*(y*z + w*x), 1.0f - k*(x*x + y*y)}}};
    if (inverted) {
        for (auto &v : r.row) {
            v.x = -v.x;
            v.z = -v.z;
        }
    }
    rz(r, j[2]);
    ry(r, j[0]);
    rx(r, j[1]);
    observe(sample_us, r);
    return true;
}

bool Encoder_Attitude::update_mt11(uint64_t sample_us, const float v[3], Vector j, unsigned mount_mode)
{
    if (!accept(sample_us) || !v || !finite_vector({v[0], v[1], v[2]}) || !finite_vector(j)) {
        return false;
    }
    constexpr float PI = 3.14159265f;
    constexpr float SLANT = -0.5181882381f;
    Rotation r = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    rz(r, -v[2]);
    rx(r, v[0]);
    ry(r, v[1]);
    // MT11 mounting(mode), applied as Rz(-z) Ry(-v) Rx(-u).
    switch (mount_mode) {
    case 1: break;
    case 2: ry(r, -PI); break;
    case 3: rz(r, -PI); rx(r, -0.5f * PI); break;
    case 4: rx(r, 0.5f * PI); break;
    default: return false;
    }
    rz(r, j.z);
    rx(r, SLANT);
    ry(r, j.y);
    rx(r, j.x);
    observe(sample_us, r);
    return true;
}

Encoder_Attitude::Angles Encoder_Attitude::attitude() const
{
    const Vector *r = estimate_.row;
    return {atan2f(-r[2].x, sqrtf(r[2].y * r[2].y + r[2].z * r[2].z)),
            atan2f(r[2].y, r[2].z), atan2f(r[1].x, r[0].x)};
}

}  // namespace Gimbal
