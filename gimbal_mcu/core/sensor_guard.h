// Detection of inertial and joint sensors that are stuck, saturated or implausible.
//
// Stock has none of this: with a dead sensor it keeps driving at 2 V. Limits are in
// milliseconds of continuous evidence, so a single bad sample never trips.
#pragma once

#include "imu.h"

namespace Gimbal {

enum class Sensor_Fault : uint8_t {
    IMU_READ,            // driver reported a failed read, or every word is 0 or -1
    IMU_STUCK,           // no word changed, or one word never changed
    IMU_SATURATED,
    IMU_IMPLAUSIBLE,     // almost no measured gravity
    ENCODER_READ,        // driver reported a failed read, or count out of range
    ENCODER_JUMP,        // joint cannot move that fast
    ENCODER_STUCK,       // camera turned but the count did not
    ENCODER_RANGE,       // roll joint where the axis mix is undefined
    GRAVITY_MISMATCH,    // vehicle attitude plus joints contradicts the accelerometer
    TIMING,              // clock repeated, went backwards or paused for over 10 ms
};

constexpr uint32_t sensor_fault_bit(Sensor_Fault fault)
{
    return uint32_t{1} << static_cast<uint8_t>(fault);
}

struct Encoder_Raw {
    uint16_t count[AXIS_COUNT];  // 0 to 4095, Axis order
    uint8_t valid_axes;
};

class Sensor_Guard {
public:
    static constexpr uint16_t ENCODER_COUNTS = 4096;
    static constexpr uint16_t READ_MS = 5;
    static constexpr uint16_t IMU_FROZEN_MS = 50;     // all six words
    static constexpr uint16_t WORD_FROZEN_MS = 250;   // any one word
    static constexpr uint16_t GYRO_RAIL_MS = 5;         // rates are wrong: gyro_railed()
    static constexpr uint16_t GYRO_SATURATED_MS = 250;  // no joint can turn this far: fault
    static constexpr uint16_t ACCEL_SATURATED_MS = 100;
    static constexpr uint16_t NO_GRAVITY_MS = 1000;
    static constexpr uint16_t JUMP_MS = 2;
    static constexpr uint16_t JUMP_COUNTS = 64;       // 5.6 degrees between two ticks
    static constexpr uint16_t CENTRE_STUCK_MS = 500;
    static constexpr uint16_t STABILISE_STUCK_MS = 400;  // the controller must see a held joint first
    static constexpr uint16_t FOLLOW_STUCK_MS = 5000;
    static constexpr uint16_t ROLL_RANGE_MS = 50;
    static constexpr uint16_t MISMATCH_MS = 1000;

    void configure(uint32_t tick_hz);
    void reset();

    // Every tick, before the samples are used. Writes the counts to use, replacing a
    // failed or impossible reading by the last good one until the fault trips.
    uint32_t check_raw(bool imu_valid, const Imu_Raw &imu, const Encoder_Raw &encoder,
                       uint16_t count[AXIS_COUNT]);

    // A hard knock can exceed 500 deg/s. The gyro loops must stop, but that is no fault yet.
    bool gyro_railed() const { return gyro_saturated_ >= ticks_from_ms(GYRO_RAIL_MS); }

    // The controller calls yaw held, its count stands still, but the gyro says that it turns.
    bool yaw_adrift() const { return drift_rad_ > 0.0872665f || drift_rad_ < -0.0872665f; }

    bool gyro_on_rail() const { return gyro_saturated_ != 0 && !gyro_railed(); }

    struct Motion {
        float camera_rad[AXIS_COUNT];   // unwrapped camera attitude per axis
        float joint_rads[AXIS_COUNT];   // joint rates implied by the gyro
        float q_v[AXIS_COUNT];
        uint16_t count[AXIS_COUNT];
        uint8_t near_stop_axes;
        bool stabilising;  // camera held against gravity or heading, so joints must move
        bool centring;     // encoder loop drives the joints
        bool yaw_held;     // yaw joint is held to a position, so a still count proves nothing
        uint8_t held_axes; // an outside force is known to hold the joint still
        bool following;    // yaw reference may turn with the vehicle
        float yaw_target_rad;
        bool roll_guarded;
        bool aided;
        Vector3 aid_gravity;
        Vector3 mean_accel_g;
    };
    uint32_t check_motion(const Motion &motion);  // 1 kHz

private:
    uint16_t ticks_from_ms(uint16_t ms) const { return static_cast<uint16_t>(ms * ticks_per_ms_); }

    struct Frozen {
        uint16_t count, still_ms, driven_ms;
        float camera_rad, last_camera_rad, driven_rad;
        float yaw_target_rad;
    };

    uint16_t ticks_per_ms_{4};
    int16_t last_word_[6]{};
    uint16_t word_ticks_[6]{};
    uint16_t dead_ticks_{}, frozen_ticks_{}, gyro_saturated_{}, accel_saturated_{};
    uint16_t last_count_[AXIS_COUNT]{};
    uint16_t encoder_bad_[AXIS_COUNT]{}, encoder_jump_[AXIS_COUNT]{};
    Frozen frozen_[AXIS_COUNT]{};
    uint16_t no_gravity_ms_{}, roll_range_ms_{}, mismatch_ms_{}, settle_ms_{};
    float drift_rad_{};
    uint16_t drift_count_{};
    bool has_imu_{};
    bool has_count_[AXIS_COUNT]{};
};

}  // namespace Gimbal
