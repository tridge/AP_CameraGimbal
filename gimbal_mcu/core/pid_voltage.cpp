#include "pid_voltage.h"

namespace Gimbal {

void Pid_Voltage::configure(const Axis_Profile &axis, const Axis_Gains &gains)
{
    pid_ = {gains.kp, gains.ki, gains.kd, axis.voltage_max_v, 0.0f};
}

void Pid_Voltage::reset()
{
    pid_.integral_torque = 0.0f;
}

bool Pid_Voltage::step(float, float error_rad, float rate_rads, float dt_s,
                   float demand_limit, Axis_Output &output, bool &saturated)
{
    pid_.torque_limit = demand_limit;
    float voltage_v = 0.0f;
    if (!axis_pid_step(&pid_, error_rad, rate_rads, dt_s, &voltage_v)) {
        return false;
    }
    output = {Drive_Kind::VOLTAGE, 0.0f, 0.0f, 0.0f, voltage_v};
    saturated = voltage_v >= pid_.torque_limit || voltage_v <= -pid_.torque_limit;
    return true;
}

}  // namespace Gimbal
