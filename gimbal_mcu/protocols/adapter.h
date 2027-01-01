// Translates between the protocol records and the controller's records.
#pragma once

#include "../core/pointing.h"
#include "types.h"

namespace Gimbal {
namespace Protocol {

static_assert(ROLL_AXIS == Gimbal::ROLL && PITCH_AXIS == Gimbal::PITCH && YAW_AXIS == Gimbal::YAW,
              "both layers must order the axes alike");

// Each axis keeps its own frame. Who steps the controller decides whether it can serve them.
inline Gimbal::Command controller_command(const Motion_Command &in)
{
    Gimbal::Command out{};
    out.receipt_us = in.receipt_us;
    out.expiry_us = in.expiry_us;
    for (uint8_t i = 0; i < AXES; i++) {
        out.angle_rad[i] = in.angle_rad[i];
        out.rate_rads[i] = in.rate_rads[i];
    }
    out.source = in.source == Link_Source::CAMERA ? Source::CAMERA : Source::VEHICLE;
    switch (in.motion) {
    case Motion::KEEP_ALIVE: out.mode = Mode::KEEP_ALIVE; break;
    case Motion::HOLD: out.mode = Mode::HOLD; break;
    case Motion::ANGLE: out.mode = Mode::ANGLE; break;
    case Motion::RATE: out.mode = Mode::RATE; break;
    case Motion::CENTER: out.mode = Mode::RECENTER; break;
    }
    out.earth_axes = in.earth_axes;
    out.axes = in.axes;
    out.takeover = in.takeover;
    return out;
}

static_assert(static_cast<uint8_t>(State::UPDATE_PENDING) == APCAM_GMCU_UPDATE_PENDING &&
                  static_cast<uint8_t>(Source::DIAGNOSTIC) == APCAM_GMCU_OWNER_DIAGNOSTIC &&
                  static_cast<uint8_t>(Mode::RECENTER) == 3 && static_cast<uint8_t>(Stop_Reason::DISARMED) == 1 &&
                  static_cast<uint8_t>(Stop_Reason::LEASE_EXPIRED) == 2 && static_cast<uint8_t>(Stop_Reason::FAULT) == 3 &&
                  static_cast<uint8_t>(Stop_Reason::UPDATE) == 4 &&
                  static_cast<uint8_t>(Command_Result::NO_HEADING) <= APCAM_GMCU_REFUSAL_MASK,
              "6B/60 uses the controller's own numbers");

inline Gimbal::Attitude aircraft_attitude(const Vehicle_Attitude &in)
{
    Gimbal::Attitude out{};
    out.time_us = in.receipt_us;
    for (uint8_t i = 0; i < 4; i++) {
        out.quaternion_wxyz[i] = in.quaternion_wxyz[i];
    }
    out.valid = in.valid;
    return out;
}

// Replaces the joint pose with the stabilised one. The pose is withheld until the
// attitude and the mounting are known.
constexpr uint8_t HEALTH_UNKNOWN = 0;
constexpr uint8_t HEALTH_OK = 1;
constexpr uint8_t HEALTH_DEGRADED = 2;
constexpr uint8_t HEALTH_FAILED = 3;

inline void add_pointing(const Pointing_Status &in, uint64_t pose_us, Status &out)
{
    for (uint8_t i = 0; i < AXES; i++) {
        out.angle_rad[i] = in.angle_rad[i];
        out.rate_rads[i] = in.rate_rads[i];
    }
    out.pose_us = pose_us;
    out.pose_valid = in.aligned;
    out.mounting = static_cast<Mounting>(in.mount);
    out.horizon_degraded = in.horizon_degraded;
    if (in.horizon_degraded && out.health == HEALTH_OK) {
        out.health = HEALTH_DEGRADED;
    }
    out.earth_axes = (1U << ROLL_AXIS) | (1U << PITCH_AXIS);
    out.motion_mode = in.yaw_mode == Yaw_Mode::LOCK ? 0 : 1;
}

// Describes the controller after each step. It remembers the accepted motion mode, which
// the controller's output does not carry.
class Reporter {
public:
    // command is the one given to the same step, or null.
    Status report(uint64_t now_us, const Sample &sample, const Command *command, const Output &output,
                  Mounting mounting, bool settings_failed = false)
    {
        Status out = basic(sample, output, mounting);
        if (output.state != State::ACTIVE) {
            mode_ = Mode::HOLD;
            out.mode = MODE_NONE;
        } else {
            if (command && output.command_result == Command_Result::ACCEPTED && command->mode != Mode::KEEP_ALIVE) {
                mode_ = command->mode;
                expiry_us_ = command->expiry_us;
            }
            if (now_us >= expiry_us_) {
                mode_ = Mode::HOLD;
            }
            out.mode = static_cast<uint8_t>(mode_);
        }
        // Kept for long enough to be in several status messages.
        if (output.command_result > Command_Result::ACCEPTED) {
            refusal_ = output.command_result;
            refused_us_ = now_us;
        } else if (output.command_result == Command_Result::ACCEPTED || now_us - refused_us_ >= REFUSAL_US) {
            refusal_ = Command_Result::NONE;
        }
        out.refusal = static_cast<uint8_t>(refusal_);
        for (uint8_t i = 0; i < AXES; i++) {
            const Degraded reason = output.degraded_reason[i];
            out.degraded_axes |= static_cast<uint8_t>((reason == Degraded::HELD ? 1U : reason == Degraded::TRACKING ? 8U : 0U) << i);
        }
        out.state = static_cast<uint8_t>(output.state);
        out.owner = static_cast<uint8_t>(output.lease_source);
        out.stop_reason = static_cast<uint8_t>(output.stop_reason);
        out.health = HEALTH_OK;
        if (output.state == State::FAULT) {
            out.health = HEALTH_FAILED;
        } else if (output.state == State::BOOT || output.state == State::CHECKS) {
            out.health = HEALTH_UNKNOWN;
        } else if (output.unproven_axes || output.degraded_axes || settings_failed) {
            out.health = HEALTH_DEGRADED;
        }
        return out;
    }

private:
    static constexpr uint64_t REFUSAL_US = 1000000;
    static constexpr uint8_t MODE_NONE = 255;

    static Status basic(const Sample &sample, const Output &output, Mounting mounting);

    Mode mode_{Mode::HOLD};
    uint64_t expiry_us_{};
    Command_Result refusal_{Command_Result::NONE};
    uint64_t refused_us_{};
};

inline Status Reporter::basic(const Sample &sample, const Output &output, Mounting mounting)
{
    Status out{};
    out.pose_us = sample.time_us;
    for (uint8_t i = 0; i < AXES; i++) {
        out.angle_rad[i] = sample.angle_rad[i];
        out.rate_rads[i] = sample.rate_rads[i];
    }
    out.pose_valid = sample.valid_axes == Gimbal::ALL_AXES;
    out.faulted = output.state == State::FAULT;
    out.fault_bits = output.fault_bits;
    out.mounting = mounting;
    out.motion_mode = 2;  // joint control holds the camera to the vehicle, which is FPV
    // A new fault code must be given a meaning here.
    static_assert(Fault::LAST == Fault::UNCALIBRATED, "map the added fault code");
    const uint32_t sensor = fault_bit(Fault::SAMPLE_FUTURE) | fault_bit(Fault::SAMPLE_REVERSED) |
                            fault_bit(Fault::SAMPLE_STALE) | fault_bit(Fault::AXIS_INVALID) |
                            fault_bit(Fault::NON_FINITE) | fault_bit(Fault::SENSOR_MISMATCH) |
                            fault_bit(Fault::UNCALIBRATED);
    const uint32_t motor = fault_bit(Fault::DRIVE) | fault_bit(Fault::OVERSPEED) |
                           fault_bit(Fault::OPPOSED) | fault_bit(Fault::STALLED) | fault_bit(Fault::TRACKING) |
                           fault_bit(Fault::OVERLOAD);
    out.mavlink_failure_flags = ((output.fault_bits & sensor) ? 8U : 0U) |   // ENCODER_ERROR
                                ((output.fault_bits & motor) ? 32U : 0U) |   // MOTOR_ERROR
                                ((output.fault_bits & ~(sensor | motor)) ? 64U : 0U);  // SOFTWARE_ERROR
    return out;
}

}  // namespace Protocol
}  // namespace Gimbal
