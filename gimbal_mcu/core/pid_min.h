// Calibrated angle and rate in, bounded torque out, using the C11 reference PID.
#pragma once

#include "profile.h"

extern "C" {
#include "../axis_pid.h"
}

namespace Gimbal {

class Pid_Min {
public:
    static constexpr Algorithm_Descriptor descriptor{
        "pid_min", Algorithm_Id::PID_MIN, 1, 1, Numeric_Format::FLOAT32, Drive_Kind::TORQUE,
        INPUT_ANGLE | INPUT_RATE, 500, 5000, sizeof(axis_pid), 0};

    void configure(const Axis_Profile &axis, const Axis_Gains &gains);
    void reset();
    // demand_limit is in this drive's unit and never exceeds the profile limit.
    // Returns false without a usable demand if the inputs cannot be controlled.
    bool step(float setpoint_rad, float error_rad, float rate_rads, float dt_s,
              float demand_limit, Axis_Output &output, bool &saturated);

private:
    axis_pid pid_{};
};

static_assert(sizeof(Pid_Min) == Pid_Min::descriptor.state_bytes, "declared state size");

}  // namespace Gimbal
