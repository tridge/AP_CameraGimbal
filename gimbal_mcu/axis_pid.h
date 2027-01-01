#pragma once

#include <stdbool.h>

// Each gain converts radians, radian-seconds or radians/second to torque (N m).
struct axis_pid {
    float kp;
    float ki;
    float kd;
    float torque_limit;
    float integral_torque;
};

// Zero-initialize integral_torque before the first sample. The caller resolves
// joint limits and coordinate frames before supplying the signed position error.
// Invalid samples clear accumulated torque and return false with zero output.
bool axis_pid_step(struct axis_pid *axis, float error_rad, float rate_rad_s,
                   float dt_s, float *torque_nm);
