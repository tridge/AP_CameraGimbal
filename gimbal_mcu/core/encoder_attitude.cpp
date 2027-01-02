// Attitude-aided algorithm by Pieter van Goor. The standalone gravity
// correction, velocity aiding and delay prediction are extensions.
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

Vector scaled(Vector v, float k)
{
    return {v.x * k, v.y * k, v.z * k};
}

float seconds(uint64_t us)
{
    return static_cast<float>(static_cast<uint32_t>(us)) * 1.0e-6f;
}

bool plausible_gravity(Vector a)
{
    const float n = dot(a, a);
    return n >= 0.9f * 0.9f && n <= 1.1f * 1.1f;
}

Rotation from_gravity(Vector accel_g)
{
    const Vector up = unit(accel_g);
    // Choose zero yaw unless the right axis is nearly vertical.
    const Vector axis = fabsf(up.x) < 0.9999f ? Vector{1, 0, 0} : Vector{0, 1, 0};
    const Vector north = unit(cross(up, axis));
    return {{cross(north, up), north, up}};
}

// A standalone heading can be half a turn from the first absolute fix.
// Near pi the skew innovation vanishes. The longest corresponding row
// sum then gives a well-conditioned rotation axis (either sign at pi).
Vector half_turn_axis(const Rotation &a, const Rotation &b, Vector error)
{
    Vector axis{};
    for (unsigned i = 0; i < 3; i++) {
        const Vector sum = add_scaled(a.row[i], b.row[i], 1.0f);
        if (dot(sum, sum) > dot(axis, axis)) {
            axis = sum;
        }
    }
    return scaled(unit(axis), dot(axis, error) < 0.0f ? -1.0f : 1.0f);
}

}  // namespace

bool Encoder_Attitude::integrate(uint64_t now_us, Vector gyro_rad_s, Vector accel_g)
{
    const uint64_t elapsed = now_us - now_us_;
    const bool bad_time = ticking_ && (now_us <= now_us_ || elapsed > MAX_STEP_US);
    const float dt = ticking_ ? seconds(elapsed) : 0.0f;
    const Vector delta = scaled(add_scaled(gyro_rad_s, bias_, -1.0f), dt);
    if (bad_time || !finite_vector(gyro_rad_s) || !(dot(delta, delta) <= 0.25f)) {
        reset();
        return false;
    }
    now_us_ = now_us;
    ticking_ = true;
    seeded_this_tick_ = false;
    const bool aided = observed_ && now_us - sample_us_ <= MAX_AGE_US;
    mode_ = aided ? Mode::ATTITUDE_AIDED : Mode::STANDALONE;
    if (!valid_) {
        if (plausible_gravity(accel_g)) {
            estimate_ = from_gravity(accel_g);
            last_tilt_us_ = now_us;
            seeded_this_tick_ = valid_ = true;
        }
        return true;
    }

    Vector step = delta;
    if (aided) {
        // Pieter van Goor's SO(3) observer from gimbal_attitude.py.
        // vex(skew(R^T R_meas)) is half the sum of these row crosses.
        Vector error{};
        for (unsigned i = 0; i < 3; i++) {
            error = add_scaled(error, cross(reference_.row[i], estimate_.row[i]), 0.5f);
        }
        if (aligning_) {
            // Acquire a previously unobservable heading without stepping the
            // output or learning the arbitrary initial heading as gyro bias.
            float trace = 0.0f;
            for (unsigned i = 0; i < 3; i++) {
                trace += dot(reference_.row[i], estimate_.row[i]);
            }
            const float n = dot(error, error);
            // Once within about 3 degrees start learning bias. Otherwise
            // even a modest yaw bias could keep acquisition active forever.
            if (trace > 2.9975f) {
                bias_ = add_scaled(bias_, error, -KI * dt);
            }
            if (trace < 1.0f && n < 1.0e-4f) {
                error = half_turn_axis(estimate_, reference_, error);
            } else if (trace < 1.0f || n > 0.25f) {
                error = unit(error);
            }
            const float gain = trace < 1.0f || n > 0.25f ? 0.5f : 1.0f;
            step = add_scaled(step, error, gain * dt);
            aligning_ = trace < 2.9999f;
        } else {
            step = add_scaled(step, error, KP * dt);
            bias_ = add_scaled(bias_, error, -KI * dt);
        }
        propagate(reference_, delta);
    }
    const float n = dot(accel_g, accel_g);
    const bool record = aided && n > 0.01f && n < 16.0f;
    if (!record) {
        bins_ = 0;
        history_[head_] = {};
        have_up_ = false;
    }
    if (have_up_ && now_us_ - velocity_us_ <= MAX_AGE_US) {
        // Rotate the ENU tilt innovation (up_enu cross vertical) back
        // into the camera frame. It has no component about vertical.
        const Vector tilt = add_scaled(scaled(estimate_.row[0], up_enu_.y), estimate_.row[1], -up_enu_.x);
        step = add_scaled(step, tilt, 0.25f * dt);
        mode_ = Mode::NAVIGATION_AIDED;
    }
    propagate(estimate_, step);
    if (record) {
        record_force({dot(estimate_.row[0], accel_g), dot(estimate_.row[1], accel_g),
                      dot(estimate_.row[2], accel_g)}, static_cast<uint32_t>(elapsed));
    } else if (!aided) {
        correct_tilt(accel_g, dt);
    }
    bias_ = {limit_bias(bias_.x), limit_bias(bias_.y), limit_bias(bias_.z)};
    return true;
}

// Keep short integrals, not an ever-growing sum. This bounds both the
// memory use and rounding error over long flights. A pair of velocity
// fixes may span 300 ms and the newer fix may itself be 300 ms old.
void Encoder_Attitude::record_force(Vector force, uint32_t elapsed_us)
{
    if (history_[head_].duration_us >= 20000) {
        head_ = (head_ + 1) % HISTORY;
        history_[head_] = {};
        if (bins_ < HISTORY) {
            bins_++;
        }
    }
    if (!bins_) {
        bins_ = 1;
        previous_force_ = force;
    } else {
        const Vector mean = scaled(add_scaled(force, previous_force_, 1.0f), 0.5f);
        previous_force_ = force;
        force = mean;
    }
    Bin &bin = history_[head_];
    bin.sum = add_scaled(bin.sum, force, static_cast<float>(elapsed_us));
    bin.duration_us += elapsed_us;
}

// Average specific force in ENU over precisely the velocity difference
// interval. Approximate the fraction of each boundary bin by its mean.
bool Encoder_Attitude::mean_force(uint32_t age_us, uint32_t interval_us, Vector &mean) const
{
    const uint32_t end = age_us + interval_us;
    Vector sum{};
    uint32_t back = 0;
    for (unsigned i = 0; i < bins_; i++) {
        const Bin &bin = history_[(head_ + HISTORY - i) % HISTORY];
        const uint32_t next = back + bin.duration_us;
        if (next > age_us) {
            const uint32_t hi = next < end ? next : end;
            const uint32_t lo = back > age_us ? back : age_us;
            const float fraction = static_cast<float>(hi - lo) / static_cast<float>(bin.duration_us);
            sum = add_scaled(sum, bin.sum, fraction);
            if (next >= end) {
                mean = scaled(sum, 1.0f / static_cast<float>(interval_us));
                return true;
            }
        }
        back = next;
    }
    return false;
}

// Without an aircraft reference, only tilt and the bias perpendicular
// to gravity are observable. Coast briefly through a rejected reading.
void Encoder_Attitude::correct_tilt(Vector accel_g, float dt)
{
    if (!plausible_gravity(accel_g)) {
        if (now_us_ - last_tilt_us_ > MAX_AGE_US) {
            valid_ = false;
            bias_ = {};
        }
        return;
    }
    last_tilt_us_ = now_us_;
    const Vector error = cross(unit(accel_g), estimate_.row[2]);
    propagate(estimate_, scaled(error, dt));
    bias_ = add_scaled(bias_, error, -0.05f * dt);
}

bool Encoder_Attitude::update_velocity_ned(uint64_t sample_us, Vector velocity)
{
    // A rejected jump breaks the pair but still consumes its timestamp.
    // The first valid velocity may have timestamp zero.
    const bool seen = have_velocity_ || velocity_us_ != 0;
    if (!ticking_ || sample_us > now_us_ || now_us_ - sample_us > MAX_AGE_US ||
        !finite_vector(velocity) || (seen && sample_us <= velocity_us_)) {
        return false;
    }
    const uint64_t interval = sample_us - velocity_us_;
    if (have_velocity_ && interval < 10000) {
        return false;
    }
    have_up_ = false;
    if (have_velocity_ && interval <= MAX_AGE_US) {
        const Vector dv = add_scaled(velocity, velocity_ned_, -1.0f);
        const Vector a = scaled({dv.y, dv.x, -dv.z}, 1.0f / (9.80665f * seconds(interval)));
        // A discontinuity breaks the difference chain. Start a new pair.
        if (!(dot(a, a) <= 4.0f)) {
            velocity_us_ = sample_us;
            have_velocity_ = false;
            return false;
        }
        Vector mean;
        if (mean_force(static_cast<uint32_t>(now_us_ - sample_us), static_cast<uint32_t>(interval), mean)) {
            up_enu_ = add_scaled(mean, a, -1.0f);
            const Vector residual = add_scaled(up_enu_, {0, 0, 1}, -1.0f);
            if (dot(residual, residual) < 0.15f * 0.15f && plausible_gravity(up_enu_)) {
                up_enu_ = unit(up_enu_);
                have_up_ = true;
            }
        }
    }
    velocity_ned_ = velocity;
    velocity_us_ = sample_us;
    have_velocity_ = true;
    return true;
}

bool Encoder_Attitude::predict(Rotation &vehicle, uint64_t sample_us, const Vector *rates_frd) const
{
    if (!rates_frd) {
        return true;
    }
    const uint64_t age = now_us_ - sample_us;
    if (age > 150000 || !finite_vector(*rates_frd)) {
        return false;
    }
    // Constant body-rate prediction before the mount and current joints.
    const Vector d = scaled({rates_frd->y, rates_frd->x, -rates_frd->z}, seconds(age));
    const float n = dot(d, d);
    if (!(n <= 1.0f)) {
        return false;
    }
    if (n > 0.0f) {
        const float angle = sqrtf(n);
        const float s = sinf(angle) / angle;
        const float c = n < 1.0e-4f ? 0.5f : (1.0f - cosf(angle)) / n;
        for (Vector &row : vehicle.row) {
            const Vector first = cross(row, d);
            row = add_scaled(add_scaled(row, first, s), cross(first, d), c);
        }
    }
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
    if (!valid_ || seeded_this_tick_) {
        aligning_ = false;
        estimate_ = measurement;
        bias_ = {};
        valid_ = true;
        seeded_this_tick_ = false;
    } else if (mode_ == Mode::STANDALONE) {
        aligning_ = true;
    }
    if (mode_ == Mode::STANDALONE) {
        mode_ = Mode::ATTITUDE_AIDED;
    }
    last_tilt_us_ = sample_us;
}

bool Encoder_Attitude::update_a8(uint64_t sample_us, const float q[4], const float j[3], bool inverted,
                                 const Vector *rates_frd)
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
    if (!predict(r, sample_us, rates_frd)) {
        return false;
    }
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

bool Encoder_Attitude::update_mt11(uint64_t sample_us, const float v[3], Vector j, unsigned mount_mode,
                                   const Vector *rates_frd)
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
    if (!predict(r, sample_us, rates_frd)) {
        return false;
    }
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
