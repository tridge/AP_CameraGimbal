// Gyro and vehicle/encoder attitude observer based on Pieter van Goor's
// gimbal_attitude.py. Camera axes are right, forward, up (RFU).
#pragma once

#include <stdint.h>

namespace Gimbal {

class Encoder_Attitude {
public:
    enum class Mode : uint8_t { STANDALONE, ATTITUDE_AIDED, NAVIGATION_AIDED };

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

    // Call first on every gyro tick. Specific force is in g, +Z at level
    // rest. Omit it if unavailable. False means bad gyro data or timing.
    bool integrate(uint64_t now_us, Vector gyro_rad_s, Vector accel_g = {});

    // Supply new healthy samples after integrate(). Use local monotonic
    // microseconds at the epoch of the estimate, including any known lag.
    // Joints are calibrated radians at the current tick. With vehicle body
    // rates (FRD rad/s) we predict attitude to this tick. Otherwise align
    // upstream. Do not pass rates for an already extrapolated attitude.
    // A8: vehicle FRD to NED, scalar first. Joint order ROLL, PITCH, YAW.
    bool update_a8(uint64_t sample_us, const float vehicle_wxyz[4],
                   const float joints_rpy[3], bool inverted, const Vector *rates_frd = nullptr);
    // MT11: mt_select() pitch, roll, heading and mt11_joints() x, y, z.
    bool update_mt11(uint64_t sample_us, const float vehicle_pry[3],
                     Vector joints_rad, unsigned mount_mode, const Vector *rates_frd = nullptr);

    // NED velocity in m/s. True if a sample was stored. Two distinct
    // samples are needed for acceleration. Takes effect on the next tick.
    bool update_velocity_ned(uint64_t sample_us, Vector velocity_m_s);

    // Check valid() before using outputs. Standalone yaw is relative.
    bool valid() const { return valid_; }
    Mode mode() const { return mode_; }
    const Rotation &rotation() const { return estimate_; }
    Vector bias_rad_s() const { return bias_; }
    Angles attitude() const;

private:
    bool accept(uint64_t sample_us) const;
    bool predict(Rotation &vehicle, uint64_t sample_us, const Vector *rates_frd) const;
    void observe(uint64_t sample_us, const Rotation &measurement);
    void correct_tilt(Vector accel_g, float dt);
    void record_force(Vector force, uint32_t elapsed_us);
    bool mean_force(uint32_t age_us, uint32_t interval_us, Vector &mean) const;

    struct Bin {
        Vector sum; // ENU specific force integrated in g microseconds
        uint32_t duration_us;
    };
    static constexpr unsigned HISTORY = 32;
    Bin history_[HISTORY]{};
    unsigned head_{};
    unsigned bins_{};
    Vector previous_force_{};

    Rotation estimate_{};
    Rotation reference_{};
    Vector bias_{};
    Vector velocity_ned_{};
    Vector up_enu_{};
    uint64_t now_us_{};
    uint64_t sample_us_{};
    uint64_t velocity_us_{};
    uint64_t last_tilt_us_{};
    Mode mode_{Mode::STANDALONE};
    bool ticking_{};
    bool observed_{};
    bool valid_{};
    bool seeded_this_tick_{};
    bool aligning_{};
    bool have_velocity_{};
    bool have_up_{};
};

}  // namespace Gimbal
