// One rigid joint per axis, driven by the controller's torque. For host tests only.
#pragma once

#include "../core/types.h"

namespace Protocol_Test {

enum class Motor { WORKING, STUCK, REVERSED };

// Advances the joints by one 1 ms tick under the last output.
inline void move_joints(Motor motor, const Gimbal::Output &output, Gimbal::Sample &sample)
{
    const float inertia = 0.0002f;   // kg m2, the synthetic pitch load of simulation.py
    const float damping = 0.0004f;  // N m s/rad
    for (uint8_t i = 0; i < Gimbal::AXIS_COUNT; i++) {
        const bool driven = (output.enabled_axes & Gimbal::axis_bit(i)) != 0;
        if (motor == Motor::STUCK || !driven) {
            sample.rate_rads[i] = 0.0f;  // stops when released, as if friction held it
            continue;
        }
        const float torque = motor == Motor::REVERSED ? -output.axis[i].torque_nm : output.axis[i].torque_nm;
        sample.rate_rads[i] += (torque - damping * sample.rate_rads[i]) / inertia * 0.001f;
        sample.angle_rad[i] += sample.rate_rads[i] * 0.001f;
    }
}

}  // namespace Protocol_Test
