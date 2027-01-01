#include "vehicle_aid.h"

#include <math.h>

#include "units.h"

namespace Gimbal {

void Vehicle_Aid::receive(uint64_t now_us, const Attitude &aircraft)
{
    if (!aircraft.valid || aircraft.time_us > now_us || now_us - aircraft.time_us > MAX_AGE_US ||
        (has_message_ && aircraft.time_us <= last_us_)) {
        return;
    }
    const float *q = aircraft.quaternion_wxyz;
    const float length = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!(length > 0.98f && length < 1.02f)) {
        return;
    }
    const float scale = 1.0f / sqrtf(length);
    for (uint8_t i = 0; i < 4; i++) {
        q_[i] = q[i] * scale;
    }
    last_us_ = aircraft.time_us;
    has_message_ = true;
    if (messages_ < UINT16_MAX) {
        messages_++;
    }
}

void Vehicle_Aid::end_second()
{
    enough_ = messages_ >= MIN_MESSAGES;
    messages_ = 0;
}

bool Vehicle_Aid::fresh(uint64_t now_us) const
{
    return enough_ && now_us >= last_us_ && now_us - last_us_ <= MAX_AGE_US;
}

void Vehicle_Aid::project(const Joint_Trig &joints, bool inverted)
{
    // Vehicle forward-right-down to north-east-down, then both sides to right-forward-up
    // and east-north-up by exchanging X with Y and negating Z.
    const float w = q_[0], x = q_[1], y = q_[2], z = q_[3];
    const float n[3][3] = {{1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - w * z), 2.0f * (x * z + w * y)},
                           {2.0f * (x * y + w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - w * x)},
                           {2.0f * (x * z - w * y), 2.0f * (y * z + w * x), 1.0f - 2.0f * (x * x + y * y)}};
    // An inverted gimbal is turned half way about the vehicle's forward axis.
    const float side = inverted ? -1.0f : 1.0f;
    const float base[3][3] = {{side * n[1][1], n[1][0], -side * n[1][2]},
                              {side * n[0][1], n[0][0], -side * n[0][2]},
                              {-side * n[2][1], -n[2][0], side * n[2][2]}};
    const Matrix3 j = joint_rotation(joints);
    float row[3];
    for (uint8_t i = 0; i < 3; i++) {
        row[i] = base[2][0] * j.m[0][i] + base[2][1] * j.m[1][i] + base[2][2] * j.m[2][i];
    }
    gravity_ = {row[0], row[1], row[2]};
    const float east = base[0][0] * j.m[0][0] + base[0][1] * j.m[1][0] + base[0][2] * j.m[2][0];
    const float north = base[1][0] * j.m[0][0] + base[1][1] * j.m[1][0] + base[1][2] * j.m[2][0];
    vehicle_yaw_ = atan2f(north, east);
}

void Vehicle_Aid::update_yaw(bool aided, bool current, float camera_yaw_rad, float dt_s)
{
    constexpr float LIMIT_RADS = 0.06108652f;
    constexpr uint16_t SETTLE = 5000;
    const float yaw_rads = dt_s > 0.0f ? wrap_pi(camera_yaw_rad - previous_camera_yaw_) / dt_s : 0.0f;
    previous_camera_yaw_ = camera_yaw_rad;
    if (!aided) {
        settle_ = 0;
        return;
    }
    if (resync_) {
        resync_ = false;
        if (settle_ > 4000) {
            settle_ = 3999;
        }
    }
    if (!current) {
        yaw_ = wrap_pi(yaw_ + yaw_rads * dt_s);
        yaw_out_ = wrap_pi(yaw_out_ + yaw_rads * dt_s);
        return;
    }
    const float last = yaw_;
    float gain = 1.0f;
    if (settle_ < SETTLE) {
        settle_++;
        correction_ = clamp(correction_, 0.3f * LIMIT_RADS);
        integral_ = clamp(integral_, 0.3f * LIMIT_RADS);
        yaw_ = vehicle_yaw_;
        gain = 0.05f;
    } else {
        yaw_ = wrap_pi(last + (yaw_rads + correction_) * dt_s);
        const float error = clamp(wrap_pi(vehicle_yaw_ - yaw_), LIMIT_RADS);
        integral_ = clamp(integral_ + 0.01f * error * dt_s, LIMIT_RADS);
        correction_ = clamp(integral_ + 0.1f * error, LIMIT_RADS);
    }
    // Stock counts turns here, and loses float precision over a long flight.
    yaw_out_ = gain == 1.0f ? yaw_ : wrap_pi(yaw_out_ + gain * wrap_pi(yaw_ - yaw_out_));
}

}  // namespace Gimbal
