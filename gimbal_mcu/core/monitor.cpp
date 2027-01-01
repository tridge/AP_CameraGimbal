#include "monitor.h"

#include "trajectory.h"
#include "units.h"

namespace Gimbal {

namespace {

float magnitude(float value)
{
    return value < 0.0f ? -value : value;
}

}  // namespace

void Axis_Monitor::configure(const Axis_Profile &axis)
{
    *this = Axis_Monitor{};
    limits_ = axis.protection;
    full_limit_ = Gimbal::demand_limit(axis);
    has_rate_ = (axis.inputs & INPUT_RATE) != 0;
    continuous_ = axis.continuous;
}

void Axis_Monitor::start(uint64_t now_us, uint64_t sample_us, float angle_rad)
{
    demand_ = 0.0f;
    opposed_direction_ = 0;
    prove_direction_ = 0;
    stall_from_rad_ = angle_rad;
    previous_rad_ = angle_rad;
    mismatch_rad_ = 0.0f;
    stall_since_us_ = now_us;
    tracking_since_us_ = now_us;
    hold_since_us_ = now_us;
    mismatch_since_us_ = sample_us;
    previous_us_ = sample_us;
    proven_ = limits_.startup_demand == 0.0f;
}

float Axis_Monitor::demand_limit() const
{
    return proven_ ? full_limit_ : full_limit_ * limits_.startup_demand;
}

void Axis_Monitor::applied(const Axis_Output &demand)
{
    demand_ = demand.kind == Drive_Kind::TORQUE ? demand.torque_nm
            : demand.kind == Drive_Kind::VOLTAGE ? demand.voltage_v : 0.0f;
}

float Axis_Monitor::change(float to_rad, float from_rad) const
{
    return continuous_ ? wrap_angle(to_rad - from_rad) : to_rad - from_rad;
}

// A working drive slows any joint that moves against it. Travel uses the angle sensor and
// speed only its magnitude, so a wrong sign on either sensor cannot hide the motion.
bool Axis_Monitor::opposed(float angle_rad, float rate_rads)
{
    if (magnitude(demand_) < limits_.opposed_demand * demand_limit()) {
        opposed_direction_ = 0;
        return false;
    }
    const int8_t direction = demand_ > 0.0f ? 1 : -1;
    const float speed = magnitude(rate_rads);
    const float along = change(angle_rad, opposed_from_rad_) * static_cast<float>(direction);
    if (direction != opposed_direction_ || along > 0.0f ||
        speed < opposed_speed_rads_ * (1.0f - limits_.opposed_slowing)) {
        opposed_direction_ = direction;
        opposed_from_rad_ = angle_rad;
        opposed_speed_rads_ = speed;
        return false;
    }
    if (speed > opposed_speed_rads_) {
        opposed_speed_rads_ = speed;
    }
    return -along > limits_.opposed_travel_rad;
}

bool Axis_Monitor::stalled(uint64_t now_us, float angle_rad, float error_rad)
{
    if (magnitude(error_rad) <= limits_.stall_error_rad ||
        magnitude(change(angle_rad, stall_from_rad_)) > limits_.stall_travel_rad) {
        stall_from_rad_ = angle_rad;
        stall_since_us_ = now_us;
        return false;
    }
    return now_us - stall_since_us_ >= limits_.stall_us;
}

bool Axis_Monitor::mistracked(uint64_t now_us, float error_rad)
{
    if (magnitude(error_rad) <= limits_.tracking_error_rad) {
        tracking_since_us_ = now_us;
        return false;
    }
    return now_us - tracking_since_us_ >= limits_.tracking_us;
}

// Works in sample time, so a repeated or late sample is not a disagreement.
bool Axis_Monitor::mismatched(uint64_t sample_us, float angle_rad, float rate_rads)
{
    if (sample_us <= previous_us_) {
        return false;
    }
    const float dt_s = seconds_from_us(static_cast<uint32_t>(sample_us - previous_us_));
    mismatch_rad_ += rate_rads * dt_s - change(angle_rad, previous_rad_);
    previous_us_ = sample_us;
    previous_rad_ = angle_rad;
    if (magnitude(mismatch_rad_) > limits_.mismatch_rad) {
        return true;
    }
    if (sample_us - mismatch_since_us_ >= limits_.mismatch_us) {
        mismatch_since_us_ = sample_us;  // forget slow drift such as sensor bias
        mismatch_rad_ = 0.0f;
    }
    return false;
}

void Axis_Monitor::prove(uint64_t now_us, float angle_rad, float error_rad)
{
    if (magnitude(error_rad) > limits_.startup_hold_rad) {
        hold_since_us_ = now_us;
    } else if (now_us - hold_since_us_ >= limits_.startup_hold_us) {
        proven_ = true;
    }
    const bool driven = magnitude(demand_) >= limits_.opposed_demand * demand_limit();
    const int8_t direction = !driven ? int8_t{0} : demand_ > 0.0f ? int8_t{1} : int8_t{-1};
    if (direction != prove_direction_) {
        prove_direction_ = direction;
        prove_from_rad_ = angle_rad;
    } else if (direction &&
               change(angle_rad, prove_from_rad_) * static_cast<float>(direction) >= limits_.startup_travel_rad) {
        proven_ = true;
    }
}

uint32_t Axis_Monitor::check(uint64_t now_us, uint64_t sample_us, float angle_rad, float rate_rads, float error_rad)
{
    uint32_t faults = 0;
    if (has_rate_ && limits_.opposed_demand > 0.0f) {
        faults |= opposed(angle_rad, rate_rads) ? fault_bit(Fault::OPPOSED) : 0U;
        faults |= mismatched(sample_us, angle_rad, rate_rads) ? fault_bit(Fault::SENSOR_MISMATCH) : 0U;
    }
    if (limits_.stall_us) {
        faults |= stalled(now_us, angle_rad, error_rad) ? fault_bit(Fault::STALLED) : 0U;
        faults |= mistracked(now_us, error_rad) ? fault_bit(Fault::TRACKING) : 0U;
    }
    if (!faults && !proven_) {
        prove(now_us, angle_rad, error_rad);
    }
    return faults;
}

}  // namespace Gimbal
