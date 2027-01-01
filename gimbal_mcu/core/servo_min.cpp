#include "servo_min.h"

namespace Gimbal {

void Servo_Min::configure(const Axis_Profile &axis, const Axis_Gains &)
{
    min_rad_ = axis.min_rad;
    max_rad_ = axis.max_rad;
}

bool Servo_Min::step(float setpoint_rad, float, float, float, float, Axis_Output &output, bool &saturated)
{
    // The trajectory already respects travel. Refuse rather than repair a violation.
    if (!(setpoint_rad >= min_rad_ && setpoint_rad <= max_rad_)) {
        return false;
    }
    output = {Drive_Kind::POSITION, 0.0f, 0.0f, setpoint_rad, 0.0f};
    saturated = false;
    return true;
}

}  // namespace Gimbal
