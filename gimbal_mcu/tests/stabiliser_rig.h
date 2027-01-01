// Closed loop of the stabiliser and the synthetic plant with a virtual clock.
#pragma once

#include <cmath>
#include <functional>

#include "../sim/gimbal_plant.h"

namespace Test {

constexpr double DEG = M_PI / 180.0;

struct Loop {
    Sim::Gimbal_Plant plant;
    Gimbal::Stabiliser stabiliser{};
    Gimbal::Stabiliser_Input input{};
    Gimbal::Stabiliser_Output output{};
    std::function<Sim::Base_Motion(double)> base;
    std::function<void(Loop &)> tamper;  // edits the input before each step
    unsigned tick_hz;
    unsigned vehicle_hz{0};
    uint64_t tick{0};
    bool inverted{false};

    explicit Loop(const Sim::Plant_Config &config, std::function<Sim::Base_Motion(double)> motion = nullptr)
        : plant(config), base(std::move(motion)), tick_hz(config.tick_hz)
    {
        stabiliser.init(Sim::Gimbal_Plant::controller_config(tick_hz));
        input.enable = true;
        input.yaw_mode = Gimbal::Yaw_Mode::FOLLOW;
        for (float &limit : input.voltage_limit_v) limit = 5.0f;
        plant.set_base(pose(0));
    }

    double time_s() const { return static_cast<double>(tick) / tick_hz; }

    Sim::Base_Motion pose(double t) const
    {
        Sim::Base_Motion m = base ? base(t) : Sim::Base_Motion{};
        if (inverted) m.angle_rad[Gimbal::ROLL] += M_PI;
        return m;
    }

    void step()
    {
        plant.step(output.q_v, pose(time_s()));
        tick++;
        input.time_us = tick * 1000000U / tick_hz;
        input.imu = plant.imu();
        input.imu_valid = true;
        input.encoder = plant.encoder();
        if (vehicle_hz && tick % (tick_hz / vehicle_hz) == 0) {
            input.aircraft = plant.vehicle(input.time_us, inverted);
        }
        if (tamper) tamper(*this);
        stabiliser.step(input, output);
    }

    template <typename F> void run(double seconds, F each)
    {
        for (long n = std::lround(seconds * tick_hz); n > 0; n--) {
            step();
            each();
        }
    }
    void run(double seconds)
    {
        run(seconds, [] {});
    }

    // True camera attitude relative to the mounting, in degrees.
    double roll_deg() const { return plant.camera().roll_rad / DEG * (inverted ? -1 : 1); }
    double pitch_deg() const
    {
        const double p = plant.camera().pitch_rad / DEG;
        return inverted ? std::remainder(p - 180, 360) : p;
    }
};

}  // namespace Test
