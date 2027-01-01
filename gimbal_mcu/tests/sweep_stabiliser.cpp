// Closed-loop sweep over SYNTHETIC motor and inertia values.
// Usage: sweep_stabiliser FIRST_SEED COUNT   random plants inside the declared range
//        sweep_stabiliser gain               one-axis loop gain from far below to far above
// Prints one JSON line per plant. Exit status 1 if any plant in the declared range fails.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "stabiliser_rig.h"

using namespace Gimbal;
using Test::DEG;

namespace {

struct Result {
    bool stabilised{}, pass{};
    double worst_deg{}, rest_rads{}, buzz_v{}, final_deg{};
    uint32_t faults{};
};

// Start up, ride a moving base, turn to a target, then stand still.
Result fly(Sim::Plant_Config c, double shake)
{
    const auto base = [shake](double t) {
        const double a = shake * std::clamp(t - 2.0, 0.0, 1.0) * std::clamp(6.0 - t, 0.0, 1.0);
        Sim::Base_Motion m;
        m.angle_rad = {a * 6 * DEG * std::sin(5 * t), a * 5 * DEG * std::sin(8 * t), a * 8 * DEG * std::sin(3 * t)};
        m.accel_mss = {a * 1.0 * std::sin(6 * t), a * 1.0 * std::cos(7 * t), a * 0.5 * std::sin(20 * t)};
        return m;
    };
    Test::Loop loop(c, base);
    Result r;
    loop.run(2.5);
    r.stabilised = loop.output.state == Stabiliser_State::STABILISE;
    loop.input.yaw_mode = Yaw_Mode::LOCK;
    bool held = r.stabilised;
    loop.run(3.5, [&] {
        r.worst_deg = std::max({r.worst_deg, std::fabs(loop.roll_deg()), std::fabs(loop.pitch_deg())});
        held = held && loop.output.state == Stabiliser_State::STABILISE;
    });
    loop.stabiliser.command_angle(-0.7f, 0.5f);
    loop.run(3.0);
    double speed = 0, buzz = 0, last = loop.output.q_v[PITCH];
    long n = 0;
    loop.run(0.5, [&] {
        for (double w : loop.plant.joint_rads()) speed += w * w;
        buzz += std::pow(loop.output.q_v[PITCH] - last, 2);
        last = loop.output.q_v[PITCH];
        n++;
    });
    r.rest_rads = std::sqrt(speed / static_cast<double>(n));
    r.buzz_v = std::sqrt(buzz / static_cast<double>(n));
    r.final_deg = std::max(std::fabs(loop.roll_deg()), std::fabs(loop.pitch_deg() + 0.7 / DEG));
    r.faults = loop.output.faults;
    r.pass = held && loop.output.state == Stabiliser_State::STABILISE && r.worst_deg < 2.0 && r.final_deg < 1.0 &&
             r.rest_rads < 0.15 && r.faults == 0;
    return r;
}

void print(const char *kind, double key, const Sim::Plant_Config &c, const Result &r)
{
    printf("{\"kind\":\"%s\",\"key\":%g,\"pass\":%s,\"worst_deg\":%.3f,\"final_deg\":%.3f,\"rest_rads\":%.4f,"
           "\"q_step_rms_v\":%.4f,\"faults\":%u,\"nm_per_v\":[%.3g,%.3g,%.3g],\"camera_inertia\":[%.3g,%.3g,%.3g],"
           "\"frames\":[%.3g,%.3g],\"delay_ticks\":[%u,%u]}\n",
           kind, key, r.pass ? "true" : "false", r.worst_deg, r.final_deg, r.rest_rads, r.buzz_v, r.faults,
           c.torque_nm_per_v[0], c.torque_nm_per_v[1], c.torque_nm_per_v[2], c.camera_inertia[0], c.camera_inertia[1],
           c.camera_inertia[2], c.roll_frame_inertia[1], c.yaw_frame_inertia[2], c.demand_delay_ticks, c.imu_delay_ticks);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "gain")) {
        const int delay = getenv("DELAY") ? atoi(getenv("DELAY")) : 1;
        for (double factor : {0.1, 0.15, 0.2, 0.25, 0.35, 0.5, 0.7, 1.0, 1.4, 2.0, 2.8, 4.0, 5.0, 5.6, 6.5, 8.0, 10.0, 14.0}) {
            Sim::Plant_Config c;
            c.demand_delay_ticks = c.imu_delay_ticks = static_cast<unsigned>(delay);
            for (int i = 0; i < 3; i++) c.torque_nm_per_v[i] *= factor, c.back_emf_nms[i] *= factor;
            print("gain", factor, c, fly(c, 1));
        }
        return 0;
    }
    if (argc != 3) return 2;
    int failed = 0;
    const uint32_t first = static_cast<uint32_t>(atoi(argv[1]));
    for (uint32_t seed = first; seed < first + static_cast<uint32_t>(atoi(argv[2])); seed++) {
        std::mt19937 random(seed);
        const auto log_uniform = [&random](double low, double high) {
            return low * std::pow(high / low, std::uniform_real_distribution<double>(0, 1)(random));
        };
        Sim::Plant_Config c;
        c.seed = seed;
        // Declared range. What matters is K, the joint acceleration per volt: pitch 50 to
        // 400, roll and yaw 20 to 200 rad/s^2 per V, each for motors of 1.5 to 6 mN m per V.
        // Every axis draws its own values, so neighbours can differ by more than ten times.
        double inertia[AXIS_COUNT];
        for (int i = 0; i < 3; i++) {
            c.torque_nm_per_v[i] = log_uniform(1.5e-3, 6.0e-3);
            c.back_emf_nms[i] = 0.02 * c.torque_nm_per_v[i];
            inertia[i] = c.torque_nm_per_v[i] / (i == PITCH ? log_uniform(50, 400) : log_uniform(20, 200));
            c.coulomb_nm[i] = log_uniform(5e-5, 8e-4);
            c.viscous_nms[i] = log_uniform(1e-6, 3e-5);
            c.camera_moment_kgm[i] = std::uniform_real_distribution<double>(-3e-5, 3e-5)(random);
        }
        c.camera_inertia = {inertia[PITCH], 0.6 * inertia[ROLL], 0.4 * inertia[YAW]};
        c.roll_frame_inertia = {0, 0.4 * inertia[ROLL], 0.3 * inertia[YAW]};
        c.yaw_frame_inertia = {0, 0, 0.3 * inertia[YAW]};
        c.winding_s = log_uniform(5e-5, 4e-4);
        c.demand_delay_ticks = random() % 2;
        c.imu_delay_ticks = random() % 2;
        const Result r = fly(c, 1);
        print("random", seed, c, r);
        failed += !r.pass;
    }
    return failed ? 1 : 0;
}
