// Synthetic three-axis gimbal on a moving base, for host tests only.
//
// Every number here is INVENTED. The A8 Mini's torque constant, winding, inertia,
// balance and friction have not been measured. The structure is real: coupled rigid
// bodies (yaw, roll, pitch from outside in), gravity imbalance, back EMF, Coulomb and
// viscous friction, winding lag, whole-tick delays and quantised, noisy sensors.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <random>

#include "../core/stabiliser.h"

namespace Sim {

using Vec = std::array<double, 3>;
using Mat = std::array<Vec, 3>;

struct Plant_Config {
    // Index order roll, pitch, yaw, as in the core.
    Vec torque_nm_per_v{3.0e-3, 3.0e-3, 3.0e-3};
    Vec back_emf_nms{6.0e-5, 6.0e-5, 6.0e-5};  // drag torque per rad/s from the winding
    Vec coulomb_nm{4.0e-4, 4.0e-4, 4.0e-4};
    Vec viscous_nms{1.0e-5, 1.0e-5, 1.0e-5};
    Vec camera_inertia{1.5e-5, 1.5e-5, 1.5e-5};     // about camera X, Y, Z in kg m^2
    Vec roll_frame_inertia{1.0e-5, 1.0e-5, 1.0e-5};
    Vec yaw_frame_inertia{1.0e-5, 1.0e-5, 1.0e-5};
    Vec camera_moment_kgm{5.0e-6, 2.0e-5, 1.0e-5};  // mass times centre of gravity offset
    double winding_s{0.0002};
    unsigned demand_delay_ticks{1};  // on top of the one tick between sample and output
    unsigned imu_delay_ticks{1};
    double gyro_noise_degs{0.08};
    double accel_noise_g{0.003};
    Vec gyro_bias_degs{0.1, -0.1, 0.05};
    Vec motor_sign{1.0, 1.0, 1.0};
    double stop_rad[3][2]{{-0.7, 0.7}, {-2.4, 0.9}, {-2.9, 2.9}};
    unsigned tick_hz{4000};
    unsigned substeps{4};
    uint32_t seed{1};
};

// Base attitude as roll, pitch, yaw (about Y, X, Z in order Z, Y, X) and its acceleration.
struct Base_Motion {
    Vec angle_rad{};
    Vec accel_mss{};  // level frame, without gravity
};

class Gimbal_Plant {
public:
    explicit Gimbal_Plant(const Plant_Config &config);

    void set_base(const Base_Motion &start);
    // Apply q for one tick while the base moves to the given pose.
    void step(const float q_v[3], const Base_Motion &base);

    Gimbal::Imu_Raw imu();  // reads with the calibration of calibration()
    Gimbal::Encoder_Raw encoder() const;
    static Gimbal::Stabiliser_Config controller_config(unsigned tick_hz);

    Gimbal::Euler camera() const;       // true camera attitude in the level frame
    const Vec &joint_rad() const { return joint_; }
    const Vec &joint_rads() const { return speed_; }
    Gimbal::Attitude vehicle(uint64_t time_us, bool inverted = false) const;
    void disturb(const Vec &torque_nm) { outside_ = torque_nm; }
    void set_joint(const Vec &angle_rad) { joint_ = angle_rad; }
    Plant_Config &config() { return config_; }
    static constexpr int NEUTRAL[3] = {1330, 1611, 1080};

private:
    Vec dynamics(const Vec &acceleration, const Vec &base_w, const Vec &base_dw) const;
    Mat camera_to_base() const;

    Plant_Config config_;
    Vec joint_{}, speed_{}, torque_v_{}, outside_{};
    Mat base_{};
    Vec base_w_{}, base_dw_{}, accel_{};
    std::array<std::array<double, 3>, 16> demands_{};
    std::array<Gimbal::Imu_Raw, 16> samples_{};
    unsigned tick_{};
    std::mt19937 random_;
    std::normal_distribution<double> normal_{0.0, 1.0};
};

}  // namespace Sim
