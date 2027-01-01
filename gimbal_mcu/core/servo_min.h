// Passes the limited trajectory to a position servo. No inner loop and no gains.
#pragma once

#include "profile.h"

namespace Gimbal {

class Servo_Min {
public:
    static constexpr Algorithm_Descriptor descriptor{
        "servo_min", Algorithm_Id::SERVO_MIN, 1, 1, Numeric_Format::FLOAT32, Drive_Kind::POSITION,
        INPUT_ANGLE, 500, 20000, 2 * sizeof(float), 0};

    void configure(const Axis_Profile &axis, const Axis_Gains &gains);
    void reset() {}
    bool step(float setpoint_rad, float error_rad, float rate_rads, float dt_s,
              float demand_limit, Axis_Output &output, bool &saturated);

private:
    float min_rad_{};
    float max_rad_{};
};

static_assert(sizeof(Servo_Min) == Servo_Min::descriptor.state_bytes, "declared state size");

}  // namespace Gimbal
