#include "pid_min.h"

namespace Gimbal {

void Pid_Min::configure(const Axis_Profile &axis, const Axis_Gains &gains)
{
    pid_ = {gains.kp, gains.ki, gains.kd, axis.torque_max_nm, 0.0f};
}

void Pid_Min::reset()
{
    pid_.integral_torque = 0.0f;
}

bool Pid_Min::step(float, float error_rad, float rate_rads, float dt_s,
                   float demand_limit, Axis_Output &output, bool &saturated)
{
    pid_.torque_limit = demand_limit;
    float torque_nm = 0.0f;
    if (!axis_pid_step(&pid_, error_rad, rate_rads, dt_s, &torque_nm)) {
        return false;
    }
    output = {Drive_Kind::TORQUE, torque_nm, 0.0f, 0.0f, 0.0f};
    saturated = torque_nm >= pid_.torque_limit || torque_nm <= -pid_.torque_limit;
    return true;
}

}  // namespace Gimbal
