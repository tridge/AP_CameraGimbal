// Minimal host test support. Each check prints one JSON line for the evidence report.
#pragma once

#include <initializer_list>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../core/controller.h"

namespace Test {

extern unsigned failures;
extern const char *requirement;  // plan requirement covered by the running case
extern const char *test_case;

inline void near(const char *name, double observed, double expected, double tolerance)
{
    const bool pass = fabs(observed - expected) <= tolerance;  // NaN fails
    failures += !pass;
    printf("{\"id\":\"%s\",\"test\":\"%s\",\"check\":\"%s\",\"status\":\"%s\","
           "\"expected\":\"%.9g\",\"tolerance\":\"%.3g\",\"observed\":\"%.9g\"}\n",
           requirement, test_case, name, pass ? "pass" : "fail", expected, tolerance, observed);
}

template <typename T> void equal(const char *name, T observed, T expected)
{
    near(name, static_cast<double>(observed), static_cast<double>(expected), 0.0);
}

inline void yes(const char *name, bool observed) { equal(name, observed, true); }
inline void no(const char *name, bool observed) { equal(name, observed, false); }

struct Case {
    const char *id;
    const char *name;
    void (*run)();
};

template <size_t N> int run(const Case (&cases)[N])
{
    for (const Case &entry : cases) {
        requirement = entry.id;
        test_case = entry.name;
        entry.run();
    }
    return failures ? 1 : 0;
}

// A controller with its own clock and always-fresh samples.
struct Rig {
    Gimbal::Controller controller{};
    Gimbal::Sample sample{};
    Gimbal::Output output{};
    uint64_t now_us{};

    Rig(const Gimbal::Profile &profile, const Gimbal::Gain_Set &gains, uint64_t start_us = 0)
        : now_us(start_us)
    {
        equal("fixture accepted", controller.init(profile, gains), Gimbal::Config_Error::NONE);
        for (uint8_t axis = 0; axis < Gimbal::AXIS_COUNT; axis++) {
            if (profile.axis[axis].present) {
                sample.valid_axes |= Gimbal::axis_bit(axis);
                sample.calibrated_axes |= Gimbal::axis_bit(axis);
            }
        }
    }

    void step(const Gimbal::Command *command = nullptr)
    {
        controller.step(now_us, sample, command, output);
    }

    void tick(const Gimbal::Command *command = nullptr, uint32_t period_us = 1000)
    {
        now_us += period_us;
        sample.time_us = now_us;
        step(command);
    }

    void ready()
    {
        tick();
        tick();
    }

    void activate(Gimbal::Source source = Gimbal::Source::CAMERA)
    {
        ready();
        controller.arm(source);
        tick();
    }

    // A command received at the next tick.
    Gimbal::Command command(Gimbal::Mode mode, uint32_t lifetime_us = 100000,
                            uint8_t axes = Gimbal::ALL_AXES) const
    {
        Gimbal::Command result{};
        result.receipt_us = now_us + 1000;
        result.expiry_us = result.receipt_us + lifetime_us;
        result.source = Gimbal::Source::CAMERA;
        result.mode = mode;
        result.axes = axes;
        return result;
    }
};

inline bool inhibited(const Gimbal::Output &output)
{
    bool quiet = output.enabled_axes == 0;
    for (const Gimbal::Axis_Output &axis : output.axis) {
        quiet = quiet && axis.kind == Gimbal::Drive_Kind::NONE && axis.torque_nm == 0.0f &&
                axis.rate_rads == 0.0f && axis.position_rad == 0.0f && axis.voltage_v == 0.0f;
    }
    return quiet;
}

}  // namespace Test
