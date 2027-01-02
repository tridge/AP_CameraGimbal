// Gyro and vehicle/encoder attitude observer based on Pieter van Goor's
// gimbal_attitude.py. Camera axes are right, forward, up (RFU).
#pragma once

#include <stdint.h>

namespace Gimbal {

class Encoder_Attitude {
public:
    struct Vector {
        float x, y, z;
    };
    struct Rotation {
        Vector row[3];  // camera RFU to east, north, up
    };
    struct Angles {
        float roll_rad, pitch_rad, yaw_rad;  // about Y, X, Z respectively, yaw left positive
    };

    void reset() { *this = Encoder_Attitude{}; }

    // Call first on every gyro tick, even before the first measurement.
    // Timestamps are local monotonic microseconds. False means the gyro
    // or timing was bad and a new observation is needed.
    bool integrate(uint64_t now_us, Vector gyro_rad_s);

    // After integrate(), supply each healthy vehicle observation once.
    // sample_us identifies the source sample. Align vehicle and calibrated
    // encoder angles to the current tick before calling. Angles in radians.
    // A8: vehicle FRD to NED, scalar first. Joint order ROLL, PITCH, YAW.
    bool update_a8(uint64_t sample_us, const float vehicle_wxyz[4],
                   const float joints_rpy[3], bool inverted);
    // MT11: mt_select() pitch, roll, heading and mt11_joints() x, y, z.
    bool update_mt11(uint64_t sample_us, const float vehicle_pry[3],
                     Vector joints_rad, unsigned mount_mode);

    // Outputs are usable only while valid() and ticking. A new observation
    // after timeout seeds the estimate directly, so output can step.
    bool valid() const { return valid_; }
    const Rotation &rotation() const { return estimate_; }
    Vector bias_rad_s() const { return bias_; }
    Angles attitude() const;

private:
    bool accept(uint64_t sample_us) const;
    void observe(uint64_t sample_us, const Rotation &measurement);

    Rotation estimate_{};
    Rotation reference_{};
    Vector bias_{};
    uint64_t now_us_{};
    uint64_t sample_us_{};
    bool ticking_{};
    bool observed_{};
    bool valid_{};
};

}  // namespace Gimbal
