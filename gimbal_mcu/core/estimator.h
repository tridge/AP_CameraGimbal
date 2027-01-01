// Attitude from a gyro-propagated quaternion and a Kalman filter on the gravity direction.
//
// Roll and pitch are referenced to gravity. Yaw is integrated only and has no reference.
// The filter, its noise schedule and its limits follow stock application 0.4.9. Validity,
// the watchdogs on it and the exact covariance form are additions.
#pragma once

#include "kinematics.h"

namespace Gimbal {

enum class Attitude_Status : uint8_t {
    CONVERGING,  // not usable: no agreement with gravity yet
    VALID,
    COASTING,    // usable: no trusted gravity for now, integrating the gyro
    LOST,        // not usable: coasted too long, or estimate contradicts gravity
};

class Attitude_Estimator {
public:
    static constexpr float BIAS_LIMIT_RADS = 0.06108652f;  // 3.5 deg/s
    static constexpr uint16_t CONVERGE_MS = 200;
    static constexpr uint32_t COAST_MAX_MS = 60000;
    static constexpr uint16_t CONTRADICT_MS = 2000;
    static constexpr uint16_t UNSURE_MS = 3000;     // wait for 1 g at power-up, then start unsure
    static constexpr uint16_t WRONG_MS = 1500;      // 1 g from another direction, before believing it
    static constexpr uint16_t DEGRADED_MS = 2000;   // without trusted gravity, before reporting it
    static constexpr uint16_t STILL_MS = 30000;     // no vehicle accelerates along a line for so long

    void reset();

    // For the comparison with stock only: its law without the additions below.
    void set_stock(bool stock) { stock_ = stock; }

    // The gyro was wrong for a while. Forget the attitude but keep the bias and heading.
    void reacquire();

    // Trust gravity more for the next 5 s, e.g. after a commanded move.
    void boost() { boost_request_ = true; }

    // One update, nominally at 1 kHz. Zero dt_s is allowed on the first call. Aiding
    // replaces measured acceleration by a gravity direction from the vehicle.
    void update(const Vector3 &accel_g, const Vector3 &gyro_rads, float dt_s, const Vector3 *aid_gravity);

    const Euler &attitude() const { return attitude_; }
    Attitude_Status status() const { return status_; }
    // Usable, but the horizon may be off: long without trusted gravity, or never sure of it.
    bool degraded() const { return status_ == Attitude_Status::COASTING && (unsure_ || coast_ms_ >= DEGRADED_MS); }
    bool valid() const { return status_ == Attitude_Status::VALID || status_ == Attitude_Status::COASTING; }
    Vector3 bias_rads() const { return {bias_[0].value, bias_[1].value, bias_[2].value}; }
    float noise() const { return noise_; }
    bool rejecting() const { return reject_; }
    const Vector3 &mean_accel_g() const { return mean_accel_; }
    float mean_norm_g() const { return mean_norm_; }

private:
    // Float sum with a carried remainder, so very small bias steps are not lost.
    struct Accumulator {
        float value, remainder;
        void add(float step, float limit);
    };

    // Stock averages over a 100-sample ring whose sum holds the newest 99. Both numbers
    // are kept because the rejection thresholds were tuned with them.
    struct Window {
        static constexpr uint8_t SIZE = 100;
        float ring[SIZE], sum, lap;
        void add(uint8_t index, float value);
    };

    void set_attitude(float roll, float pitch, float yaw);
    void correct(const Vector3 &measured, float gravity[3]);
    void schedule_noise(const Vector3 &measured, const Vector3 &gyro_rads, bool aided);
    void average(const Vector3 &accel_g);
    void judge(const Vector3 &measured_unit, const float gravity[3], float dt_s);
    void weigh(const Vector3 &rate, uint32_t elapsed_ms, bool aided);

    float q_[4]{};
    float covariance_[6]{};  // xx xy xz yy yz zz
    Accumulator bias_[3]{};
    Euler attitude_{};
    Window window_[3]{};
    Vector3 mean_accel_{};
    Vector3 residual_lp_{};
    float mean_norm_{}, linear_norm_{}, norm_error_lp_{}, gyro_norm_lp_{};
    float noise_{};
    uint32_t coast_ms_{};
    uint16_t startup_left_{}, boost_left_{}, disagreement_{};
    uint16_t agree_ms_{}, contradict_ms_{};
    uint8_t window_index_{};
    float reference_g_{0.99f};  // mean_norm_ at rest. The window sums 99 of its 100 samples.
    uint32_t still_ms_{};
    uint16_t wrong_ms_{}, realign_ms_{}, gate_ms_{}, unsure_ms_{};
    bool reject_{}, boost_request_{}, accelerating_{}, unsure_{}, stock_{};
    Attitude_Status status_{};
};

}  // namespace Gimbal
