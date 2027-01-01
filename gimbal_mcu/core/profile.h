// Mechanism description and stored gains, checked before anything can arm.
#pragma once

#include "types.h"

namespace Gimbal {

enum class Algorithm_Id : uint8_t { NONE, PID_MIN, SERVO_MIN, PID_VOLTAGE };
enum class Numeric_Format : uint8_t { NONE, FLOAT32 };

// Joint measurements supplied by a profile or required by an algorithm.
constexpr uint8_t INPUT_ANGLE = 1U << 0;
constexpr uint8_t INPUT_RATE = 1U << 1;

// Detection of a drive that does not do what it is told. Fractions are of the drive's
// full demand limit, or of the start-up limit while that applies. Torque and voltage
// drives must set every field above the start-up group. A position servo may set the
// stall, tracking, yield, recover and held fields and must leave the others zero.
struct Axis_Protection {
    // Opposed motion is suspected when the joint travels this far against at least this demand without losing this fraction
    // of its speed. Braking loses speed, so it does not count. Full demand must be able to
    // shed that fraction within the travel, or a fast but healthy stop trips. With drive
    // acceleration a and slowing s that holds up to v = sqrt(2 a travel / (1 - (1 - s)^2)).
    float opposed_demand;
    float opposed_travel_rad;
    float opposed_slowing;
    // Held: error above stall_error_rad while the joint stays within stall_travel_rad.
    float stall_error_rad;
    float stall_travel_rad;
    uint32_t stall_us;
    float tracking_error_rad;
    uint32_t tracking_us;
    // Integrated speed and angle change disagree by this much within one window.
    float mismatch_rad;
    uint32_t mismatch_us;
    // Optional start-up check, off when startup_demand is zero. After arming, demand is
    // limited to this fraction until the joint follows a demand for startup_travel_rad or
    // stays within startup_hold_rad of its setpoint for startup_hold_us.
    float startup_demand;
    float startup_travel_rad;
    float startup_hold_rad;
    uint32_t startup_hold_us;
    // A suspicion turns the demand around at full strength. If our own drive pushes the wrong
    // way, that brakes the joint and then pulls it back. If something else pushes, the joint
    // gains probe_speed_rads instead, counted after probe_settle_us of sensor lag, and normal
    // demand returns. Neither within probe_us also counts as an outside force.
    float probe_speed_rads;
    uint32_t probe_settle_us;
    uint32_t probe_us;
    // A held or badly tracking joint keeps trying with this fraction of full demand, and its
    // setpoint stays within yield_error_rad of the joint. Full demand returns after the
    // error has stayed below stall_error_rad for recover_us.
    float degraded_demand;
    float yield_error_rad;
    uint32_t recover_us;
    // Motor heat. Time at the degraded limit, and time above sustained_demand. Cooler time
    // counts back down.
    uint32_t held_max_us;
    float sustained_demand;
    uint32_t sustained_us;
};

struct Axis_Profile {
    bool present;      // present axes are all required; absent axes must be zeroed
    bool continuous;   // no travel limits, angle wraps at +/- pi
    Drive_Kind drive;
    uint8_t inputs;
    float min_rad;
    float max_rad;
    float centre_rad;
    float travel_margin_rad;   // measured overshoot tolerated beyond travel
    float rate_max_rads;       // commanded trajectory limit
    float accel_max_radss;     // commanded trajectory limit
    float overspeed_rads;      // measured speed that faults, where speed is supplied
    float torque_max_nm;       // torque drives only
    float voltage_max_v;       // voltage drives only
    Axis_Protection protection;
};

// What a late tick means. The board's own watchdogs follow the same setting.
enum class Timing_Rule : uint8_t {
    BENCH,   // any tick outside period_min_us to period_max_us is a fault
    FLIGHT,  // up to FLIGHT_LATE_MAX_US is only counted. A longer pause turns the drives off until
             // ticks were good for FLIGHT_GOOD_US. A pause beyond FLIGHT_PAUSE_MAX_US, or more lost
             // time than FLIGHT_LOST_MAX_US, which drains at a hundredth of real time, is a fault.
};
constexpr uint32_t FLIGHT_LATE_MAX_US = 5000;
constexpr uint32_t FLIGHT_PAUSE_MAX_US = 50000;
constexpr uint32_t FLIGHT_GOOD_US = 20000;
constexpr uint32_t FLIGHT_LOST_MAX_US = 100000;

struct Profile {
    const char *name;
    uint32_t revision;
    bool synthetic;            // values are invented for simulation
    uint32_t period_us;        // nominal tick
    uint32_t period_min_us;
    uint32_t period_max_us;
    uint32_t sample_age_max_us;
    uint32_t command_lifetime_max_us;
    uint32_t lease_us;         // counted from arm or the last accepted command's receipt
    Axis_Profile axis[AXIS_COUNT];
    Timing_Rule timing = Timing_Rule::BENCH;
};

struct Axis_Gains {
    float kp;
    float ki;
    float kd;
};

// Gains are only meaningful for the algorithm, format and period they were tuned with.
struct Gain_Set {
    Algorithm_Id algorithm;
    uint16_t algorithm_version;
    uint16_t schema;
    Numeric_Format format;
    uint32_t period_us;
    Axis_Gains axis[AXIS_COUNT];
};

struct Algorithm_Descriptor {
    const char *name;
    Algorithm_Id id;
    uint16_t version;
    uint16_t gain_schema;
    Numeric_Format format;
    Drive_Kind drive;
    uint8_t inputs;
    uint32_t period_min_us;
    uint32_t period_max_us;
    uint32_t state_bytes;    // per axis
    uint32_t scratch_bytes;  // static scratch, excluding stack
};

enum class Config_Error : uint8_t {
    NONE,
    NO_AXES,
    TIMING,
    ALGORITHM_PERIOD,
    ABSENT_AXIS,      // an absent axis carries settings or gains
    DRIVE_MISMATCH,
    INPUT_MISSING,
    TRAVEL,
    AXIS_LIMITS,
    GAIN_IDENTITY,    // tuned for another algorithm, version, schema, format or period
    GAIN_VALUE,
    PROTECTION,       // missing or contradictory Axis_Protection
};

Config_Error validate_config(const Profile &profile, const Gain_Set &gains,
                             const Algorithm_Descriptor &algorithm);
// Full demand in the drive's own unit. Zero for drives without an effort limit.
float demand_limit(const Axis_Profile &axis);

const char *config_error_name(Config_Error error);

}  // namespace Gimbal
