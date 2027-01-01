// Calibrated angle and rate in, bounded motor voltage out. The arithmetic is the C11
// reference PID, but gains are in volts, so torque gains are refused by identity.
#pragma once

#include "profile.h"

extern "C" {
#include "../axis_pid.h"
}

namespace Gimbal {

class Pid_Voltage {
public:
    static constexpr Algorithm_Descriptor descriptor{
        "pid_voltage", Algorithm_Id::PID_VOLTAGE, 1, 2, Numeric_Format::FLOAT32, Drive_Kind::VOLTAGE,
        INPUT_ANGLE | INPUT_RATE, 500, 5000, sizeof(axis_pid), 0};

    void configure(const Axis_Profile &axis, const Axis_Gains &gains);
    void reset();
    // demand_limit is in this drive's unit and never exceeds the profile limit.
    // Returns false without a usable demand if the inputs cannot be controlled.
    bool step(float setpoint_rad, float error_rad, float rate_rads, float dt_s,
              float demand_limit, Axis_Output &output, bool &saturated);

private:
    axis_pid pid_{};  // its "torque" fields hold volts here
};

static_assert(sizeof(Pid_Voltage) == Pid_Voltage::descriptor.state_bytes, "declared state size");

}  // namespace Gimbal
