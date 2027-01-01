// A healthy gimbal must not be reported as degraded after its first moves. Torque profile, no stabiliser.
#include "../boards/sim_a8/profile.h"
#include "../core/controller.h"
#include "../tests/model_motor.h"
#include "rig.h"
int main()
{
    for (double rate : {.05, .15, .5, 1.}) for (int axis : {0, 1, 2}) for (int ms : {100, 300, 600}) {
        Controller controller; Output out{}; Sample sample{}; sample.valid_axes = sample.calibrated_axes = ALL_AXES; uint64_t now = 0; bool probed = false;
        check("profile", controller.init(sim_a8_profile, sim_a8_gains) == Config_Error::NONE);
        const auto tick = [&](const Command *c) { now += 1000; sample.time_us = now; Protocol_Test::move_joints(Protocol_Test::Motor::WORKING, out, sample); controller.step(now, sample, c, out); for (uint8_t i = 0; i < 3; i++) probed |= controller.testing(i); };
        for (int i = 0; i < 300; i++) tick(nullptr);
        controller.arm(Source::VEHICLE); tick(nullptr); tick(nullptr);
        Command c = order(Mode::RATE, uint8_t(1 << axis), 0, axis == 0 ? rate : 0, axis == 1 ? rate : 0, axis == 2 ? rate : 0); c.receipt_us = now + 1000; c.expiry_us = c.receipt_us + ms * 1000; tick(&c);
        for (int i = 0; i < 1050; i++) tick(nullptr);
        char n[100]; snprintf(n, 100, "axis %d, %.2f rad/s for %d ms: proven, working and never probed", axis, rate, ms);
        check(n, out.state == State::ACTIVE && !out.unproven_axes && !out.degraded_axes && !probed, out.unproven_axes * 16 + out.degraded_axes);
    }
}
