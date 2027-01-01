#include "trajectory.h"

#include "units.h"

namespace Gimbal {

namespace {

constexpr float RETURNED_RAD = 1.0e-5f;  // rounding must not keep a return open

float clamp(float value, float low, float high)
{
    return value < low ? low : (value > high ? high : value);
}

// Fastest speed that can still stop within distance_rad using whole ticks.
float stopping_rate(float distance_rad, float accel_radss, float dt_s)
{
    if (distance_rad <= 0.0f) {
        return 0.0f;
    }
    const float half_step = 0.5f * accel_radss * dt_s;
    const float rate = __builtin_sqrtf(half_step * half_step + 2.0f * accel_radss * distance_rad) - half_step;
    return clamp(rate, 0.0f, distance_rad / dt_s);
}

}  // namespace

float wrap_angle(float angle_rad)
{
    const float turns = angle_rad / (2.0f * PI_F);
    const int32_t nearest = static_cast<int32_t>(turns + (turns < 0.0f ? -0.5f : 0.5f));
    return clamp(angle_rad - static_cast<float>(nearest) * (2.0f * PI_F), -PI_F, PI_F);
}

void Trajectory::configure(const Axis_Profile &axis)
{
    min_rad_ = axis.min_rad;
    max_rad_ = axis.max_rad;
    rate_max_rads_ = axis.rate_max_rads;
    accel_max_radss_ = axis.accel_max_radss;
    continuous_ = axis.continuous;
    clear();
}

void Trajectory::clear()
{
    motion_ = Motion::HOLD;
    returning_ = false;
    target_ = 0.0f;
    setpoint_rad_ = 0.0f;
    setpoint_rads_ = 0.0f;
    residual_rad_ = 0.0f;
}

void Trajectory::seed(float angle_rad)
{
    clear();
    setpoint_rad_ = continuous_ ? wrap_angle(angle_rad) : clamp(angle_rad, min_rad_, max_rad_);
}

// Repeating a command keeps the pose to return to. A new kind of motion starts from here.
void Trajectory::begin(Motion motion)
{
    if (motion_ != motion) {
        motion_ = motion;
        returning_ = false;
    }
}

void Trajectory::hold()
{
    begin(Motion::HOLD);
}

void Trajectory::move_to(float angle_rad)
{
    begin(Motion::ANGLE);
    target_ = continuous_ ? wrap_angle(angle_rad) : clamp(angle_rad, min_rad_, max_rad_);
}

void Trajectory::move_at(float rate_rads)
{
    begin(Motion::RATE);
    target_ = clamp(rate_rads, -rate_max_rads_, rate_max_rads_);
}

float Trajectory::error_rad(float measured_rad) const
{
    const float error = setpoint_rad_ - measured_rad;
    return continuous_ ? wrap_angle(error) : error;
}

bool Trajectory::yield(float measured_rad, float max_error_rad, float dt_s)
{
    const float error = error_rad(measured_rad);
    const float excess = error - clamp(error, -max_error_rad, max_error_rad);
    if (excess == 0.0f) {
        return false;
    }
    if (!returning_) {
        returning_ = true;
        return_rad_ = setpoint_rad_;
    }
    const float step = rate_max_rads_ * dt_s;
    const float next = setpoint_rad_ - clamp(excess, -step, step);
    setpoint_rad_ = continuous_ ? wrap_angle(next) : clamp(next, min_rad_, max_rad_);
    setpoint_rads_ = 0.0f;
    return true;
}

void Trajectory::expire()
{
    if (motion_ != Motion::HOLD) {
        motion_ = Motion::HOLD;
        if (!returning_) {
            setpoint_rads_ = 0.0f;
        }
    }
}

void Trajectory::advance(float dt_s)
{
    float rate = 0.0f;
    const float goal = motion_ == Motion::ANGLE ? target_ : return_rad_;
    const float distance = continuous_ ? wrap_angle(goal - setpoint_rad_) : goal - setpoint_rad_;
    if (distance < RETURNED_RAD && distance > -RETURNED_RAD) {
        returning_ = false;
    }
    if (motion_ == Motion::RATE && !returning_) {
        rate = target_;
    } else if (motion_ == Motion::ANGLE || returning_) {
        rate = distance < 0.0f ? -stopping_rate(-distance, accel_max_radss_, dt_s)
                               : stopping_rate(distance, accel_max_radss_, dt_s);
    }
    if (!continuous_) {
        rate = clamp(rate, -stopping_rate(setpoint_rad_ - min_rad_, accel_max_radss_, dt_s),
                     stopping_rate(max_rad_ - setpoint_rad_, accel_max_radss_, dt_s));
    }
    const float step_rads = accel_max_radss_ * dt_s;
    rate = clamp(rate, setpoint_rads_ - step_rads, setpoint_rads_ + step_rads);
    setpoint_rads_ = clamp(rate, -rate_max_rads_, rate_max_rads_);
    // Slow rates move less than the float spacing per tick, so carry the rest.
    const float step = setpoint_rads_ == 0.0f ? 0.0f : setpoint_rads_ * dt_s + residual_rad_;
    const float next = setpoint_rad_ + step;
    residual_rad_ = step - (next - setpoint_rad_);
    setpoint_rad_ = next;
    if (continuous_) {
        setpoint_rad_ = wrap_angle(setpoint_rad_);
    } else if (setpoint_rad_ < min_rad_ || setpoint_rad_ > max_rad_) {
        setpoint_rad_ = clamp(setpoint_rad_, min_rad_, max_rad_);
        setpoint_rads_ = 0.0f;
    }
}

}  // namespace Gimbal
