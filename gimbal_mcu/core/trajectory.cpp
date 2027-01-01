#include "trajectory.h"

#include "units.h"

namespace Gimbal {

namespace {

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
}

void Trajectory::seed(float angle_rad, float rate_rads)
{
    motion_ = Motion::HOLD;
    returning_ = false;
    setpoint_rad_ = continuous_ ? wrap_angle(angle_rad) : clamp(angle_rad, min_rad_, max_rad_);
    setpoint_rads_ = clamp(rate_rads, -rate_max_rads_, rate_max_rads_);
}

void Trajectory::hold()
{
    motion_ = Motion::HOLD;
}

void Trajectory::move_to(float angle_rad)
{
    motion_ = Motion::ANGLE;
    target_ = continuous_ ? wrap_angle(angle_rad) : clamp(angle_rad, min_rad_, max_rad_);
}

void Trajectory::move_at(float rate_rads)
{
    motion_ = Motion::RATE;
    target_ = clamp(rate_rads, -rate_max_rads_, rate_max_rads_);
}

float Trajectory::error_rad(float measured_rad) const
{
    const float error = setpoint_rad_ - measured_rad;
    return continuous_ ? wrap_angle(error) : error;
}

void Trajectory::yield(float measured_rad, float max_error_rad)
{
    const float error = error_rad(measured_rad);
    if (error <= max_error_rad && error >= -max_error_rad) {
        return;
    }
    if (!returning_) {
        returning_ = true;
        return_rad_ = setpoint_rad_;
    }
    const float near_rad = measured_rad + clamp(error, -max_error_rad, max_error_rad);
    setpoint_rad_ = continuous_ ? wrap_angle(near_rad) : clamp(near_rad, min_rad_, max_rad_);
    setpoint_rads_ = 0.0f;
}

void Trajectory::expire(float measured_rad)
{
    if (returning_) {
        motion_ = Motion::HOLD;
    } else {
        seed(measured_rad, 0.0f);
    }
}

void Trajectory::advance(float dt_s)
{
    float rate = 0.0f;
    const float goal = motion_ == Motion::ANGLE ? target_ : return_rad_;
    if (returning_ && goal == setpoint_rad_) {
        returning_ = false;
    }
    if (motion_ == Motion::RATE && !returning_) {
        rate = target_;
    } else if (motion_ == Motion::ANGLE || returning_) {
        const float distance = continuous_ ? wrap_angle(goal - setpoint_rad_) : goal - setpoint_rad_;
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
    setpoint_rad_ += setpoint_rads_ * dt_s;
    const float left = goal - setpoint_rad_;
    if (returning_ && left < 1.0e-5f && left > -1.0e-5f) {
        setpoint_rad_ = goal;  // rounding must not keep the return open
    }
    if (continuous_) {
        setpoint_rad_ = wrap_angle(setpoint_rad_);
    } else if (setpoint_rad_ < min_rad_ || setpoint_rad_ > max_rad_) {
        setpoint_rad_ = clamp(setpoint_rad_, min_rad_, max_rad_);
        setpoint_rads_ = 0.0f;
    }
}

}  // namespace Gimbal
