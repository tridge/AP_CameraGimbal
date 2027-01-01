#include "profile.h"

#include "units.h"

namespace Gimbal {

namespace {

bool positive(float value)
{
    return __builtin_isfinite(value) && value > 0.0f;
}

bool within(float value, float low, float high)
{
    return value >= low && value <= high;  // false for NaN
}

bool fraction(float value)
{
    return value > 0.0f && value <= 1.0f;
}

bool effort_drive(Drive_Kind drive)
{
    return drive == Drive_Kind::TORQUE || drive == Drive_Kind::VOLTAGE;
}

bool stall_unset(const Axis_Protection &p)
{
    return p.stall_error_rad == 0.0f && p.stall_travel_rad == 0.0f && p.stall_us == 0 &&
           p.tracking_error_rad == 0.0f && p.tracking_us == 0 && p.yield_error_rad == 0.0f &&
           p.recover_us == 0 && p.held_max_us == 0;
}

bool effort_unset(const Axis_Protection &p)
{
    return p.opposed_demand == 0.0f && p.opposed_travel_rad == 0.0f && p.opposed_slowing == 0.0f &&
           p.mismatch_rad == 0.0f && p.mismatch_us == 0 && p.probe_speed_rads == 0.0f && p.probe_settle_us == 0 &&
           p.probe_us == 0 && p.degraded_demand == 0.0f && p.sustained_demand == 0.0f && p.sustained_us == 0;
}

bool startup_unset(const Axis_Protection &p)
{
    return p.startup_demand == 0.0f && p.startup_travel_rad == 0.0f && p.startup_hold_rad == 0.0f &&
           p.startup_hold_us == 0;
}

bool protection_valid(const Axis_Profile &axis, uint32_t period_max_us)
{
    const Axis_Protection &p = axis.protection;
    const bool stall_set = positive(p.stall_error_rad) && positive(p.stall_travel_rad) &&
                           p.stall_us > period_max_us && positive(p.tracking_error_rad) &&
                           p.tracking_error_rad > p.stall_error_rad && p.tracking_us > period_max_us &&
                           positive(p.yield_error_rad) && p.yield_error_rad > p.stall_error_rad &&
                           p.recover_us > period_max_us && p.held_max_us > p.stall_us;
    if (!effort_drive(axis.drive)) {
        return effort_unset(p) && startup_unset(p) && (stall_set || stall_unset(p));
    }
    const bool startup_set = fraction(p.startup_demand) && positive(p.startup_travel_rad) &&
                             positive(p.startup_hold_rad) && p.startup_hold_rad < p.stall_error_rad &&
                             p.startup_hold_us > period_max_us;
    return stall_set && fraction(p.opposed_demand) && positive(p.opposed_travel_rad) &&
           fraction(p.opposed_slowing) && positive(p.mismatch_rad) && p.mismatch_us > period_max_us &&
           positive(p.probe_speed_rads) && p.probe_settle_us > 0 && p.probe_us > p.probe_settle_us && fraction(p.degraded_demand) &&
           fraction(p.sustained_demand) && p.sustained_us > p.stall_us &&
           (startup_set || startup_unset(p));
}

bool unused(const Axis_Profile &axis, const Axis_Gains &gains)
{
    return !axis.continuous && axis.drive == Drive_Kind::NONE && axis.inputs == 0 &&
           axis.min_rad == 0.0f && axis.max_rad == 0.0f && axis.centre_rad == 0.0f &&
           axis.travel_margin_rad == 0.0f && axis.rate_max_rads == 0.0f &&
           axis.accel_max_radss == 0.0f && axis.overspeed_rads == 0.0f &&
           axis.torque_max_nm == 0.0f && axis.voltage_max_v == 0.0f &&
           effort_unset(axis.protection) && stall_unset(axis.protection) && startup_unset(axis.protection) &&
           gains.kp == 0.0f && gains.ki == 0.0f && gains.kd == 0.0f;
}

bool travel_valid(const Axis_Profile &axis)
{
    if (!within(axis.travel_margin_rad, 0.0f, PI_F)) {
        return false;
    }
    if (axis.continuous) {
        if (axis.drive == Drive_Kind::POSITION) {
            return false;  // a position servo has a fixed range
        }
        // Travel limits on a continuous axis contradict each other.
        return axis.min_rad == 0.0f && axis.max_rad == 0.0f && within(axis.centre_rad, -PI_F, PI_F);
    }
    return within(axis.min_rad, -2.0f * PI_F, 2.0f * PI_F) &&
           within(axis.max_rad, -2.0f * PI_F, 2.0f * PI_F) && axis.min_rad < axis.max_rad &&
           within(axis.centre_rad, axis.min_rad, axis.max_rad);
}

bool limits_valid(const Axis_Profile &axis)
{
    const bool torque = axis.drive == Drive_Kind::TORQUE;
    const bool voltage = axis.drive == Drive_Kind::VOLTAGE;
    const bool speed = (axis.inputs & INPUT_RATE) != 0;
    return positive(axis.rate_max_rads) && positive(axis.accel_max_radss) &&
           (torque ? positive(axis.torque_max_nm) : axis.torque_max_nm == 0.0f) &&
           (voltage ? positive(axis.voltage_max_v) : axis.voltage_max_v == 0.0f) &&
           (speed ? positive(axis.overspeed_rads) && axis.overspeed_rads >= axis.rate_max_rads
                  : axis.overspeed_rads == 0.0f);
}

bool gains_valid(const Axis_Gains &gains, Drive_Kind drive)
{
    const float values[] = {gains.kp, gains.ki, gains.kd};
    for (const float gain : values) {
        // A position servo closes its own loop, so its schema has no gains.
        if (!__builtin_isfinite(gain) || gain < 0.0f || (!effort_drive(drive) && gain != 0.0f)) {
            return false;
        }
    }
    return true;
}

}  // namespace

Config_Error validate_config(const Profile &profile, const Gain_Set &gains,
                             const Algorithm_Descriptor &algorithm)
{
    if (profile.period_min_us == 0 || profile.period_us < profile.period_min_us ||
        profile.period_max_us < profile.period_us || profile.sample_age_max_us == 0 ||
        profile.command_lifetime_max_us == 0 || profile.lease_us < profile.command_lifetime_max_us) {
        return Config_Error::TIMING;
    }
    if (profile.period_min_us < algorithm.period_min_us || profile.period_max_us > algorithm.period_max_us) {
        return Config_Error::ALGORITHM_PERIOD;
    }
    if (gains.algorithm != algorithm.id || gains.algorithm_version != algorithm.version ||
        gains.schema != algorithm.gain_schema || gains.format != algorithm.format ||
        gains.period_us != profile.period_us) {
        return Config_Error::GAIN_IDENTITY;
    }
    bool any = false;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Axis_Profile &axis = profile.axis[i];
        if (!axis.present) {
            if (!unused(axis, gains.axis[i])) {
                return Config_Error::ABSENT_AXIS;
            }
            continue;
        }
        any = true;
        if (axis.drive != algorithm.drive) {
            return Config_Error::DRIVE_MISMATCH;
        }
        if ((axis.inputs & algorithm.inputs) != algorithm.inputs) {
            return Config_Error::INPUT_MISSING;
        }
        if (!travel_valid(axis)) {
            return Config_Error::TRAVEL;
        }
        if (!limits_valid(axis)) {
            return Config_Error::AXIS_LIMITS;
        }
        if (!protection_valid(axis, profile.period_max_us)) {
            return Config_Error::PROTECTION;
        }
        if (!gains_valid(gains.axis[i], axis.drive)) {
            return Config_Error::GAIN_VALUE;
        }
    }
    return any ? Config_Error::NONE : Config_Error::NO_AXES;
}

float demand_limit(const Axis_Profile &axis)
{
    return axis.drive == Drive_Kind::TORQUE ? axis.torque_max_nm
         : axis.drive == Drive_Kind::VOLTAGE ? axis.voltage_max_v : 0.0f;
}

const char *config_error_name(Config_Error error)
{
    switch (error) {
    case Config_Error::NONE: return "none";
    case Config_Error::NO_AXES: return "no_axes";
    case Config_Error::TIMING: return "timing";
    case Config_Error::ALGORITHM_PERIOD: return "algorithm_period";
    case Config_Error::ABSENT_AXIS: return "absent_axis";
    case Config_Error::DRIVE_MISMATCH: return "drive_mismatch";
    case Config_Error::INPUT_MISSING: return "input_missing";
    case Config_Error::TRAVEL: return "travel";
    case Config_Error::AXIS_LIMITS: return "axis_limits";
    case Config_Error::GAIN_IDENTITY: return "gain_identity";
    case Config_Error::GAIN_VALUE: return "gain_value";
    case Config_Error::PROTECTION: return "protection";
    }
    return "unknown";
}

}  // namespace Gimbal
