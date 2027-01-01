// Records exchanged with the portable controller. No vendor, OS or C++ library headers.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Gimbal {

// Internal axis order. Bit n of every axis mask is axis n.
enum Axis : uint8_t { ROLL = 0, PITCH = 1, YAW = 2 };
constexpr uint8_t AXIS_COUNT = 3;
constexpr uint8_t ALL_AXES = (1U << AXIS_COUNT) - 1U;

constexpr uint8_t axis_bit(uint8_t axis)
{
    return static_cast<uint8_t>(1U << axis);
}

enum class State : uint8_t { BOOT, CHECKS, READY, ACTIVE, FAULT, UPDATE_PENDING };

enum class Source : uint8_t { NONE, CAMERA, VEHICLE, WEB, DIAGNOSTIC };

enum class Mode : uint8_t {
    HOLD,        // slow down within the limits and hold
    ANGLE,       // move to angle_rad
    RATE,        // move at rate_rads until expiry
    RECENTER,    // move to the profile's centre
    KEEP_ALIVE,  // extend the owner's lease, never its motion
};

enum class Drive_Kind : uint8_t { NONE, TORQUE, ANGULAR_RATE, POSITION, VOLTAGE };

// Bits latched in Output::fault_bits. The lowest set bit has the highest priority.
enum class Fault : uint8_t {
    CONFIG,           // not initialised, or the profile was rejected
    TIME_REVERSED,    // now_us repeated or went backwards, including a clock wrap
    TIME_EARLY,       // tick sooner than the profile allows
    DEADLINE_MISSED,  // tick later than the profile allows
    SAMPLE_FUTURE,
    SAMPLE_REVERSED,
    SAMPLE_STALE,
    AXIS_INVALID,     // a required axis is not marked valid
    NON_FINITE,
    OUT_OF_TRAVEL,
    OVERSPEED,
    DRIVE,            // actuator driver reported a failure
    CONTROL,          // control algorithm rejected its inputs
    OPPOSED,          // our own demand drives the joint the wrong way, e.g. a reversed motor
    STALLED,          // held in place for Axis_Protection::held_max_us
    TRACKING,         // kept far from its target for held_max_us
    SENSOR_MISMATCH,  // measured speed contradicts the change in measured angle
    OVERLOAD,         // high demand for Axis_Protection::sustained_us
    UNCALIBRATED,     // a joint lost its calibration after the checks had passed
    LAST = UNCALIBRATED,
    NONE = 255,
};

constexpr uint32_t fault_bit(Fault fault)
{
    return fault == Fault::NONE ? 0U : uint32_t{1} << static_cast<uint8_t>(fault);
}

// Why an axis works with reduced demand. It recovers by itself, without a new arm.
enum class Degraded : uint8_t {
    NONE,
    HELD,      // something holds the joint still, away from its setpoint
    TRACKING,  // something keeps the joint far from its setpoint
};

enum class Stop_Reason : uint8_t { NONE, DISARMED, LEASE_EXPIRED, FAULT, UPDATE };

enum class Command_Result : uint8_t {
    NONE,  // no command supplied this tick
    ACCEPTED,
    NOT_ACTIVE,    // motion is never queued for a later arm
    BAD_SOURCE,
    FUTURE,
    EXPIRED,
    REPLAYED,      // older than the arm or than the last accepted command
    BAD_LIFETIME,  // expiry precedes receipt or exceeds the profile limit
    LEASE_HELD,    // another source owns the lease and takeover was not set
    BAD_MODE,
    BAD_FRAME,
    BAD_AXES,
    BAD_TARGET,
    NO_ATTITUDE,  // earth target while the camera's attitude is unknown or not yet aligned
    NO_HEADING,   // fixed heading wanted without a fresh vehicle heading
};

struct Attitude {
    uint64_t time_us;
    float quaternion_wxyz[4];  // scalar first, as in MAVLink
    bool valid;
};

struct Sample {
    uint64_t time_us;
    float angle_rad[AXIS_COUNT];
    float rate_rads[AXIS_COUNT];
    uint8_t valid_axes;
    uint8_t drive_fault_axes;  // from Actuator_Group::apply, any bit counts, fitted or not
    uint8_t calibrated_axes;   // angles that use a valid stored calibration
    uint64_t drive_fault_time_us;  // Actuator_Group::fault_time_us, 0 if unknown
    Attitude aircraft;
};

struct Command {
    uint64_t receipt_us;  // local monotonic time at which the request arrived
    uint64_t expiry_us;   // motion stops when now_us reaches this
    float angle_rad[AXIS_COUNT];
    float rate_rads[AXIS_COUNT];
    Source source;
    Mode mode;
    // Axes whose target is fixed to the earth: roll and pitch to the horizon, yaw to north
    // for an angle and to the present heading for a rate or hold. The others are joint
    // targets, so yaw follows the vehicle. Needs Pointing, a bare Controller refuses them.
    uint8_t earth_axes;
    uint8_t axes;   // unselected axes hold
    bool takeover;  // replace another source's active lease
};

// Exactly one demand field is meaningful, chosen by kind. All are zero when inhibited.
struct Axis_Output {
    Drive_Kind kind;
    float torque_nm;
    float rate_rads;
    float position_rad;
    float voltage_v;  // signed, e.g. the q axis of a voltage-mode motor drive
};

struct Output {
    uint8_t enabled_axes;  // the only permission to drive an axis
    Axis_Output axis[AXIS_COUNT];

    State state;
    uint32_t fault_bits;    // every cause since the last clear
    Fault primary_fault;    // highest priority cause in the tick that latched
    uint64_t fault_time_us;
    Stop_Reason stop_reason;
    Command_Result command_result;
    Source lease_source;
    uint8_t saturated_axes;
    float setpoint_rad[AXIS_COUNT];
    float setpoint_rads[AXIS_COUNT];
    uint8_t unproven_axes;  // still limited by the start-up check
    uint8_t degraded_axes;  // enabled, but yielding to an outside force
    Degraded degraded_reason[AXIS_COUNT];
    uint8_t uncalibrated_axes;     // these keep the controller in CHECKS
    uint64_t drive_fault_time_us;  // from the driver, or the tick that saw the failure
    bool probing;           // a demand is briefly turned around to tell a push from a runaway
};

// What a stabiliser wants this tick, in the controller's joint signs. See Pointing.
struct Pointing_Demand {
    Command_Result frame_result;  // verdict on the frames of this tick's command
    float voltage_v[AXIS_COUNT];
    float error_rad[AXIS_COUNT];     // what is left to do, for the axis monitors
    float setpoint_rad[AXIS_COUNT];  // joint angle being aimed at
};

// Counters stop at their maximum instead of wrapping.
struct Counters {
    uint32_t ticks;
    uint32_t rejected_commands;
    uint32_t missed_deadlines;
    uint32_t saturated_ticks;
};

constexpr void count_up(uint32_t &counter)
{
    if (counter != UINT32_MAX) {
        counter++;
    }
}

}  // namespace Gimbal
