// Mechanism description and stored gains, checked before anything can arm.
#pragma once

#include "types.h"

namespace Gimbal {

enum class Algorithm_Id : uint8_t { NONE, PID_MIN, SERVO_MIN };
enum class Numeric_Format : uint8_t { NONE, FLOAT32 };

// Joint measurements supplied by a profile or required by an algorithm.
constexpr uint8_t INPUT_ANGLE = 1U << 0;
constexpr uint8_t INPUT_RATE = 1U << 1;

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
};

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
};

Config_Error validate_config(const Profile &profile, const Gain_Set &gains,
                             const Algorithm_Descriptor &algorithm);
const char *config_error_name(Config_Error error);

}  // namespace Gimbal
