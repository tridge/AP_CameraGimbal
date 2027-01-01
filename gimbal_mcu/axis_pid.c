#include "axis_pid.h"

#include <math.h>

static float limit_torque(float value, float limit)
{
    return value > limit ? limit : (value < -limit ? -limit : value);
}

bool axis_pid_step(struct axis_pid *axis, float error_rad, float rate_rad_s,
                   float dt_s, float *torque_nm)
{
    *torque_nm = 0.0f;
    const float limit = axis->torque_limit;
    if (!isfinite(dt_s) || dt_s <= 0.0f || !isfinite(limit) || limit <= 0.0f ||
        axis->kp < 0.0f || axis->ki < 0.0f || axis->kd < 0.0f) {
        axis->integral_torque = 0.0f;
        return false;
    }

    // Derivative on measured speed avoids a torque kick on a target change.
    const float feedback = axis->kp * error_rad - axis->kd * rate_rad_s;
    const float increment = axis->ki * error_rad * dt_s;
    const float candidate = axis->integral_torque + increment;
    if (!isfinite(feedback) || !isfinite(candidate)) {
        axis->integral_torque = 0.0f;
        return false;
    }

    // Keep the integrator free to unwind while the output is saturated.
    const float demand = feedback + candidate;
    float integral = candidate;
    if (demand > limit && increment > 0.0f) {
        const float headroom = limit - feedback;
        integral = headroom > axis->integral_torque ? headroom : axis->integral_torque;
    } else if (demand < -limit && increment < 0.0f) {
        const float headroom = -limit - feedback;
        integral = headroom < axis->integral_torque ? headroom : axis->integral_torque;
    }
    axis->integral_torque = limit_torque(integral, limit);
    *torque_nm = limit_torque(feedback + axis->integral_torque, limit);
    return true;
}
