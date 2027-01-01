// Camera and joint geometry for a yaw (outer), roll, pitch (inner) gimbal.
//
// Camera body frame: X right, Y forward, Z up. Pitch is rotation about X (up positive),
// roll is about Y and yaw is about Z (left positive). A level camera measures +1 g on Z.
// Joint arrays use the Axis order in types.h.
#pragma once

#include "types.h"

namespace Gimbal {

struct Vector3 {
    float x, y, z;
};

struct Euler {
    float roll_rad, pitch_rad, yaw_rad;
};

struct Matrix3 {
    float m[3][3];
};

// Sine and cosine of each joint, refreshed when the joint angles are.
struct Joint_Trig {
    float sin_roll, cos_roll, sin_pitch, cos_pitch, sin_yaw, cos_yaw;
};

// Below this |cos(roll joint)| the axis mix stops growing (60 degrees of roll). Stock
// divides by cos(roll) without a guard, so its demands become unbounded at 90 degrees.
constexpr float MIN_COS_ROLL = 0.5f;

float clamp(float value, float limit);  // to +-limit, NaN becomes 0
float wrap_pi(float angle_rad);         // one turn at most
float wrap_turns(float angle_rad);      // any number of turns
float norm(const Vector3 &v);
bool finite(const Vector3 &v);

Joint_Trig joint_trig(const float angle_rad[AXIS_COUNT]);

// Camera body rates to equivalent joint rates, assuming a fixed base.
// Returns false when the roll joint is inside the guarded region.
bool joint_rates(const Joint_Trig &trig, const Vector3 &camera_rads, float joint_rads[AXIS_COUNT]);

// Level-frame roll, pitch and yaw rates to camera body rates at the given camera attitude.
struct Camera_Trig {
    float sin_pitch, cos_pitch, sin_roll, cos_roll;
};
Vector3 camera_rates(const Camera_Trig &trig, float roll_rads, float pitch_rads, float yaw_rads);

// Joint rotation: camera coordinates to gimbal base coordinates.
Matrix3 joint_rotation(const Joint_Trig &trig);

}  // namespace Gimbal
