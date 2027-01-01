// Flat C interface for the differential test. Variant 0 is the board profile, 1 makes yaw
// continuous, 2 is a rejected profile. Lease and lifetime are shortened so they expire often.
#include "../../core/controller.h"
#include "../../core/units.h"
#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "../../boards/sim_a8/profile.h"
#define BOARD_PROFILE sim_a8_profile
#define BOARD_GAINS sim_a8_gains
#else
#include "../../boards/sim_two_axis/profile.h"
#define BOARD_PROFILE sim_two_axis_profile
#define BOARD_GAINS sim_two_axis_gains
#endif

using namespace Gimbal;

extern "C" {

Controller *review_new(int variant, uint32_t timing[5], float limits[AXIS_COUNT][4], uint8_t flags[AXIS_COUNT])
{
    Profile profile = BOARD_PROFILE;
    Gain_Set gains = BOARD_GAINS;
    profile.command_lifetime_max_us = 15000;
    profile.lease_us = 20000;
    if (variant == 1) {
        Axis_Profile &yaw = profile.axis[YAW];
        yaw.continuous = true;
        yaw.min_rad = yaw.max_rad = yaw.centre_rad = 0.0f;
    }
    if (variant == 2) {
        gains.period_us++;
    }
    timing[0] = profile.period_min_us;
    timing[1] = profile.period_max_us;
    timing[2] = profile.sample_age_max_us;
    timing[3] = profile.command_lifetime_max_us;
    timing[4] = profile.lease_us;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Axis_Profile &axis = profile.axis[i];
        flags[i] = static_cast<uint8_t>(axis.present | axis.continuous << 1 | ((axis.inputs & INPUT_RATE) ? 4 : 0));
        limits[i][0] = (axis.continuous ? -PI_F : axis.min_rad) - axis.travel_margin_rad;
        limits[i][1] = (axis.continuous ? PI_F : axis.max_rad) + axis.travel_margin_rad;
        limits[i][2] = axis.overspeed_rads;
    }
    Controller *controller = new Controller;
    controller->init(profile, gains);
    return controller;
}

void review_delete(Controller *c) { delete c; }
bool review_arm(Controller *c, uint8_t source) { return c->arm(static_cast<Source>(source)); }
bool review_call(Controller *c, int which)
{
    switch (which) {
    case 0: c->disarm(); return true;
    case 1: return c->clear_fault();
    case 2: return c->enter_update();
    default: return c->leave_update();
    }
}

// times: now, sample, receipt, expiry. floats: angle, rate, target angle, target rate.
// bytes: valid, drive fault, has command, source, mode, frame, axes, takeover.
void review_step(Controller *c, const uint64_t times[4], const float floats[12], const uint8_t bytes[8], uint32_t out[6])
{
    Sample sample{};
    Command command{};
    sample.time_us = times[1];
    sample.valid_axes = bytes[0];
    sample.drive_fault_axes = bytes[1];
    command.receipt_us = times[2];
    command.expiry_us = times[3];
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        sample.angle_rad[i] = floats[i];
        sample.rate_rads[i] = floats[3 + i];
        command.angle_rad[i] = floats[6 + i];
        command.rate_rads[i] = floats[9 + i];
    }
    command.source = static_cast<Source>(bytes[3]);
    command.mode = static_cast<Mode>(bytes[4]);
    command.frame = static_cast<Frame>(bytes[5]);
    command.axes = bytes[6];
    command.takeover = bytes[7] != 0;
    Output output;
    c->step(times[0], sample, bytes[2] ? &command : nullptr, output);
    out[0] = static_cast<uint32_t>(output.state);
    out[1] = output.enabled_axes;
    out[2] = output.fault_bits;
    out[3] = static_cast<uint32_t>(output.command_result);
    out[4] = static_cast<uint32_t>(output.lease_source);
    out[5] = static_cast<uint32_t>(output.stop_reason);
}

}
