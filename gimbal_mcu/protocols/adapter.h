// The only file that knows both the protocol records and the controller's records.
#pragma once

#include "../core/types.h"
#include "types.h"

namespace Gimbal {
namespace Protocol {

static_assert(ROLL_AXIS == Gimbal::ROLL && PITCH_AXIS == Gimbal::PITCH && YAW_AXIS == Gimbal::YAW,
              "both layers must order the axes alike");

// Joint and earth targets cannot be mixed in one controller command. Any earth axis
// makes the whole command earth-frame, which the controller may refuse.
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
    out.frame = in.earth_axes ? Frame::EARTH : Frame::JOINT;
    out.axes = in.axes;
    out.takeover = false;  // ownership changes are the integrator's decision
    return out;
}

inline Status link_status(const Sample &sample, const Output &output, Mounting mounting)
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
    static_assert(Fault::LAST == Fault::SENSOR_MISMATCH, "map the added fault code");
    const uint32_t sensor = fault_bit(Fault::SAMPLE_FUTURE) | fault_bit(Fault::SAMPLE_REVERSED) |
                            fault_bit(Fault::SAMPLE_STALE) | fault_bit(Fault::AXIS_INVALID) |
                            fault_bit(Fault::NON_FINITE) | fault_bit(Fault::SENSOR_MISMATCH);
    const uint32_t motor = fault_bit(Fault::DRIVE) | fault_bit(Fault::OVERSPEED) |
                           fault_bit(Fault::OPPOSED) | fault_bit(Fault::STALLED) | fault_bit(Fault::TRACKING);
    out.mavlink_failure_flags = ((output.fault_bits & sensor) ? 8U : 0U) |   // ENCODER_ERROR
                                ((output.fault_bits & motor) ? 32U : 0U) |   // MOTOR_ERROR
                                ((output.fault_bits & ~(sensor | motor)) ? 64U : 0U);  // SOFTWARE_ERROR
    return out;
}

}  // namespace Protocol
}  // namespace Gimbal
