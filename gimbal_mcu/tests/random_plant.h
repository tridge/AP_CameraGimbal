// SYNTHETIC random mechanisms inside the declared range.
#pragma once

#include <cmath>
#include <random>

#include "../sim/gimbal_plant.h"

namespace Test {

inline Sim::Plant_Config random_plant(uint32_t seed)
{
    std::mt19937 random(seed);
    const auto log_uniform = [&random](double low, double high) {
        return low * std::pow(high / low, std::uniform_real_distribution<double>(0, 1)(random));
    };
    Sim::Plant_Config c;
    c.seed = seed;
    // Declared range. What matters is K, the joint acceleration per volt: pitch 50 to
    // 400, roll and yaw 20 to 200 rad/s^2 per V, each for motors of 1.5 to 6 mN m per V.
    // Every axis draws its own values, so neighbours can differ by more than ten times.
    double inertia[Gimbal::AXIS_COUNT];
    for (int i = 0; i < 3; i++) {
        c.torque_nm_per_v[i] = log_uniform(1.5e-3, 6.0e-3);
        c.back_emf_nms[i] = 0.02 * c.torque_nm_per_v[i];
        inertia[i] = c.torque_nm_per_v[i] / (i == Gimbal::PITCH ? log_uniform(50, 400) : log_uniform(20, 200));
        c.coulomb_nm[i] = log_uniform(5e-5, 8e-4);
        c.viscous_nms[i] = log_uniform(1e-6, 3e-5);
        c.camera_moment_kgm[i] = std::uniform_real_distribution<double>(-3e-5, 3e-5)(random);
    }
    c.camera_inertia = {inertia[Gimbal::PITCH], 0.6 * inertia[Gimbal::ROLL], 0.4 * inertia[Gimbal::YAW]};
    c.roll_frame_inertia = {0, 0.4 * inertia[Gimbal::ROLL], 0.3 * inertia[Gimbal::YAW]};
    c.yaw_frame_inertia = {0, 0, 0.3 * inertia[Gimbal::YAW]};
    c.winding_s = log_uniform(5e-5, 4e-4);
    c.demand_delay_ticks = random() % 2;
    c.imu_delay_ticks = random() % 2;
    return c;
}

}  // namespace Test
