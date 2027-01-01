#include "kinematics.h"

#include <math.h>

#include "units.h"

namespace Gimbal {

float clamp(float value, float limit)
{
    if (value > limit) {
        return limit;
    }
    if (value < -limit) {
        return -limit;
    }
    return value == value ? value : 0.0f;
}

float wrap_pi(float angle_rad)
{
    constexpr float PI_RAD = 3.1415927f;
    if (angle_rad > PI_RAD) {
        return angle_rad - 2.0f * PI_RAD;
    }
    if (angle_rad < -PI_RAD) {
        return angle_rad + 2.0f * PI_RAD;
    }
    return angle_rad;
}

float wrap_turns(float angle_rad)
{
    constexpr float TURN = 2.0f * PI_F;
    return wrap_pi(angle_rad - TURN * roundf(angle_rad / TURN));
}

float norm(const Vector3 &v)
{
    return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
}

bool finite(const Vector3 &v)
{
    const float sum = fabsf(v.x) + fabsf(v.y) + fabsf(v.z);
    return sum < 1.0e30f;  // false for NaN as well
}

Joint_Trig joint_trig(const float angle_rad[AXIS_COUNT])
{
    return {sinf(angle_rad[ROLL]), cosf(angle_rad[ROLL]), sinf(angle_rad[PITCH]),
            cosf(angle_rad[PITCH]), sinf(angle_rad[YAW]), cosf(angle_rad[YAW])};
}

bool joint_rates(const Joint_Trig &trig, const Vector3 &camera_rads, float joint_rads[AXIS_COUNT])
{
    const bool usable = fabsf(trig.cos_roll) >= MIN_COS_ROLL;
    const float cos_roll = usable ? trig.cos_roll : copysignf(MIN_COS_ROLL, trig.cos_roll);
    // Rate about the axis that the roll joint tilts away from the yaw joint.
    const float about_yaw = trig.sin_pitch * camera_rads.y + trig.cos_pitch * camera_rads.z;
    const float yaw_rads = about_yaw / cos_roll;
    joint_rads[PITCH] = camera_rads.x + trig.sin_roll * yaw_rads;
    joint_rads[ROLL] = trig.cos_pitch * camera_rads.y - trig.sin_pitch * camera_rads.z;
    joint_rads[YAW] = yaw_rads;
    return usable;
}

Vector3 camera_rates(const Camera_Trig &t, float roll_rads, float pitch_rads, float yaw_rads)
{
    const float turn = t.cos_roll * yaw_rads;
    return {pitch_rads - t.sin_roll * yaw_rads, t.cos_pitch * roll_rads + t.sin_pitch * turn,
            t.cos_pitch * turn - t.sin_pitch * roll_rads};
}

Matrix3 joint_rotation(const Joint_Trig &t)
{
    // Rz(yaw) Ry(roll) Rx(pitch)
    return {{{t.cos_yaw * t.cos_roll, t.cos_yaw * t.sin_roll * t.sin_pitch - t.sin_yaw * t.cos_pitch,
              t.cos_yaw * t.sin_roll * t.cos_pitch + t.sin_yaw * t.sin_pitch},
             {t.sin_yaw * t.cos_roll, t.sin_yaw * t.sin_roll * t.sin_pitch + t.cos_yaw * t.cos_pitch,
              t.sin_yaw * t.sin_roll * t.cos_pitch - t.cos_yaw * t.sin_pitch},
             {-t.sin_roll, t.cos_roll * t.sin_pitch, t.cos_roll * t.cos_pitch}}};
}

}  // namespace Gimbal
