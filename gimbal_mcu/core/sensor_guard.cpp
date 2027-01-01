#include "sensor_guard.h"

#include <math.h>

namespace Gimbal {

namespace {

// Counts consecutive evidence and reports when it has lasted long enough.
bool lasted(uint16_t &counter, bool evidence, uint16_t limit)
{
    if (!evidence) {
        counter = 0;
        return false;
    }
    if (counter < limit) {
        counter++;
    }
    return counter >= limit;
}

bool saturated(int16_t word)
{
    return word >= 32700 || word <= -32700;
}

}  // namespace

void Sensor_Guard::configure(uint32_t tick_hz)
{
    *this = Sensor_Guard{};
    ticks_per_ms_ = static_cast<uint16_t>(tick_hz / 1000U);
}

void Sensor_Guard::reset()
{
    configure(ticks_per_ms_ * 1000U);
}

uint32_t Sensor_Guard::check_raw(bool imu_valid, const Imu_Raw &imu, const Encoder_Raw &encoder,
                                 uint16_t count[AXIS_COUNT])
{
    uint32_t faults = 0;
    const int16_t word[6] = {imu.accel[0], imu.accel[1], imu.accel[2], imu.gyro[0], imu.gyro[1], imu.gyro[2]};

    bool same = true, frozen = has_imu_, one_stuck = false;
    for (uint8_t i = 0; i < 6; i++) {
        same = same && word[i] == word[0];
        const bool unchanged = has_imu_ && word[i] == last_word_[i];
        frozen = frozen && unchanged;
        one_stuck = lasted(word_ticks_[i], unchanged, ticks_from_ms(WORD_FROZEN_MS)) || one_stuck;
        last_word_[i] = word[i];
    }
    has_imu_ = true;
    const bool dead = !imu_valid || (same && (word[0] == 0 || word[0] == -1));
    if (lasted(dead_ticks_, dead, ticks_from_ms(READ_MS))) {
        faults |= sensor_fault_bit(Sensor_Fault::IMU_READ);
    }
    if (lasted(frozen_ticks_, frozen, ticks_from_ms(IMU_FROZEN_MS)) || one_stuck) {
        faults |= sensor_fault_bit(Sensor_Fault::IMU_STUCK);
    }
    const bool gyro_rail = saturated(word[3]) || saturated(word[4]) || saturated(word[5]);
    const bool accel_rail = saturated(word[0]) || saturated(word[1]) || saturated(word[2]);
    const bool gyro_lasted = lasted(gyro_saturated_, gyro_rail, ticks_from_ms(GYRO_SATURATED_MS));
    const bool accel_lasted = lasted(accel_saturated_, accel_rail, ticks_from_ms(ACCEL_SATURATED_MS));
    if (gyro_lasted || accel_lasted) {
        faults |= sensor_fault_bit(Sensor_Fault::IMU_SATURATED);
    }

    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const uint16_t raw = encoder.count[i];
        const bool bad = !(encoder.valid_axes & axis_bit(i)) || raw >= ENCODER_COUNTS;
        bool jump = false;
        if (!bad && has_count_[i]) {
            const int32_t moved = static_cast<int32_t>((raw - last_count_[i] + 6144U) % ENCODER_COUNTS) - 2048;
            jump = moved >= JUMP_COUNTS || moved <= -int32_t{JUMP_COUNTS};
        }
        if (lasted(encoder_bad_[i], bad, ticks_from_ms(READ_MS))) {
            faults |= sensor_fault_bit(Sensor_Fault::ENCODER_READ);
        }
        // Keeps counting while the reading stays away from the last good one.
        if (lasted(encoder_jump_[i], jump, ticks_from_ms(JUMP_MS))) {
            faults |= sensor_fault_bit(Sensor_Fault::ENCODER_JUMP);
        }
        if (!bad && !jump) {
            last_count_[i] = raw;
            has_count_[i] = true;
        }
        count[i] = last_count_[i];
    }
    return faults;
}

uint32_t Sensor_Guard::check_motion(const Motion &m)
{
    uint32_t faults = 0;
    const float gravity = norm(m.mean_accel_g);
    if (settle_ms_ < 200) {
        settle_ms_++;  // the accelerometer average is still filling
    } else if (lasted(no_gravity_ms_, gravity < 0.3f, NO_GRAVITY_MS)) {
        faults |= sensor_fault_bit(Sensor_Fault::IMU_IMPLAUSIBLE);
    }
    if (lasted(roll_range_ms_, m.stabilising && m.roll_guarded, ROLL_RANGE_MS)) {
        faults |= sensor_fault_bit(Sensor_Fault::ENCODER_RANGE);
    }

    bool mismatch = false;
    if (m.aided && fabsf(gravity - 1.0f) < 0.05f) {
        const float scale = 1.0f / gravity;
        const Vector3 error = {m.mean_accel_g.x * scale - m.aid_gravity.x,
                               m.mean_accel_g.y * scale - m.aid_gravity.y,
                               m.mean_accel_g.z * scale - m.aid_gravity.z};
        mismatch = norm(error) > 0.35f;  // 20 degrees. A level turn at this load reaches 18.
    }
    if (lasted(mismatch_ms_, mismatch, MISMATCH_MS)) {
        faults |= sensor_fault_bit(Sensor_Fault::GRAVITY_MISMATCH);
    }

    constexpr float TURNED_RAD = 0.1745329f;  // 10 degrees
    constexpr float FOLLOWED_RAD = 0.2617994f;
    constexpr float DRIVEN_RAD = 0.0523599f;
    constexpr float HELD_TURNED_RAD = 0.2617994f;  // 15 degrees
    constexpr float HELD_DEMAND_V = 0.1f;
    // Positive voltage lowers every count. The roll joint angle is minus its count.
    constexpr float JOINT_PER_VOLT[AXIS_COUNT] = {1.0f, -1.0f, -1.0f};
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        Frozen &f = frozen_[i];
        const bool watched = (m.stabilising || m.centring) && !(m.near_stop_axes & axis_bit(i)) &&
                             !(i == YAW && m.yaw_held);
        // A newly detected mounting changes the attitude without any movement.
        const bool renumbered = fabsf(m.camera_rad[i] - f.last_camera_rad) > 0.1f;
        if (renumbered && m.centring) {
            f.camera_rad = m.camera_rad[i];  // what the encoder loop drove so far still counts
        }
        if (!watched || (renumbered && !m.centring) || m.count[i] != f.count) {
            f = {m.count[i], 0, 0, m.camera_rad[i], m.camera_rad[i], 0.0f, m.yaw_target_rad};
            continue;
        }
        f.last_camera_rad = m.camera_rad[i];
        if (f.still_ms < UINT16_MAX) {
            f.still_ms++;
        }
        bool stuck = false;
        if (m.stabilising) {
            // A fixed joint means that the vehicle turned exactly with the camera. That is
            // normal in follow mode, so yaw then needs much longer evidence.
            const float turned = fabsf(m.camera_rad[i] - f.camera_rad);
            const float direction = m.q_v[i] * JOINT_PER_VOLT[i];
            // To the controller a failed count looks like a joint that something holds. But a
            // held joint does not turn along its demand, and the demand opposes the vehicle.
            if (fabsf(direction) >= HELD_DEMAND_V) {
                f.driven_rad += copysignf(m.joint_rads[i], m.joint_rads[i] * direction) * 0.001f;
                f.driven_rad = f.driven_rad > 0.0f ? f.driven_rad : 0.0f;
            }
            // In follow the demand turns the camera with the vehicle while the joint rests. Not if
            // its target has moved since the count last did.
            const bool follows = i == YAW && m.following && fabsf(m.yaw_target_rad - f.yaw_target_rad) < 0.1f;
            stuck = !follows && f.driven_rad > HELD_TURNED_RAD && f.still_ms >= STABILISE_STUCK_MS;
            if (!(m.held_axes & axis_bit(i))) {
                stuck = stuck || (follows
                                       ? turned > FOLLOWED_RAD && f.still_ms >= FOLLOW_STUCK_MS
                                       : turned > TURNED_RAD && f.still_ms >= STABILISE_STUCK_MS);
            }
        } else {
            const float direction = m.q_v[i] * JOINT_PER_VOLT[i];
            if (fabsf(direction) >= 1.0f) {
                f.driven_ms = f.driven_ms < UINT16_MAX ? static_cast<uint16_t>(f.driven_ms + 1U) : f.driven_ms;
                f.driven_rad += copysignf(m.joint_rads[i], m.joint_rads[i] * direction) * 0.001f;
            } else {
                f.driven_ms = 0;
                f.driven_rad = 0.0f;
            }
            stuck = f.driven_ms >= CENTRE_STUCK_MS && f.driven_rad > DRIVEN_RAD;
        }
        if (stuck) {
            faults |= sensor_fault_bit(Sensor_Fault::ENCODER_STUCK);
        }
    }
    return faults;
}

}  // namespace Gimbal
