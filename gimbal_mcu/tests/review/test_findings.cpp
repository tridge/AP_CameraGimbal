// One minimal failing case per confirmed defect. A case passes once its defect is fixed.
#include "../check.h"

#include "../../core/units.h"
#include "../../hal/actuator_group.h"
#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "../../boards/sim_a8/profile.h"
#else
#include "../../boards/sim_two_axis/profile.h"
#endif

using namespace Gimbal;
using namespace Test;

unsigned Test::failures = 0;
const char *Test::requirement = "";
const char *Test::test_case = "";

namespace {

#if defined(GIMBAL_ALGORITHM_PID_MIN)
const Profile &board = sim_a8_profile;
const Gain_Set &board_gains = sim_a8_gains;
#else
const Profile &board = sim_two_axis_profile;
const Gain_Set &board_gains = sim_two_axis_gains;
#endif

struct Drive {
    bool on;
    bool healthy;
};
const Actuator_Ops drive_ops = {
    [](void *) { return Actuator_Limits{Controller::algorithm().drive, -10.0f, 10.0f}; },
    [](void *c) { static_cast<Drive *>(c)->on = false; return Status::OK; },
    [](void *c) { static_cast<Drive *>(c)->on = true; return Status::OK; },
    [](void *, const Axis_Output &) { return Status::OK; },
    [](void *c, uint64_t &) { return static_cast<Drive *>(c)->healthy ? Status::OK : Status::FAILED; }};

// The roll drive is fitted but the profile has no roll axis. It fails for one tick.
void spare_drive()
{
    Profile profile = board;
    Gain_Set gains = board_gains;
    profile.axis[ROLL] = {};
    gains.axis[ROLL] = {};
    Drive drives[AXIS_COUNT] = {{false, true}, {false, true}, {false, true}};
    Actuator_Group group;
    yes("group starts", group.init({{&drives[0], &drive_ops}, {&drives[1], &drive_ops}, {&drives[2], &drive_ops}}));
    Rig rig(profile, gains);
    rig.activate();
    rig.sample.drive_fault_axes = group.apply(rig.output);
    yes("pitch drive on", drives[PITCH].on);
    drives[ROLL].healthy = false;
    rig.tick();
    rig.sample.drive_fault_axes = group.apply(rig.output);
    no("failure inhibits pitch", drives[PITCH].on);
    drives[ROLL].healthy = true;
    rig.tick();
    group.apply(rig.output);
    equal("failure is latched", rig.output.fault_bits, fault_bit(Fault::DRIVE));
    no("pitch stays off without a new arm", drives[PITCH].on);
}

void update_faults()
{
    Rig rig(board, board_gains);
    rig.ready();
    yes("update entered", rig.controller.enter_update());
    rig.sample.drive_fault_axes = axis_bit(PITCH);
    rig.tick();
    equal("drive fault recorded", rig.output.fault_bits, fault_bit(Fault::DRIVE));
    rig.sample.drive_fault_axes = 0;
    rig.controller.leave_update();
    rig.tick();
    equal("still needs a clear after update", rig.output.state, State::FAULT);
}

void update_without_profile()
{
    Gain_Set gains = board_gains;
    gains.period_us++;
    Controller controller;
    controller.init(board, gains);
    Output output;
    controller.step(1000, Sample{}, nullptr, output);
    const bool entered = controller.enter_update();
    controller.step(2000, Sample{}, nullptr, output);
    equal("accepted update entry persists", output.state == State::UPDATE_PENDING, entered);
}

void update_stop_reason()
{
    Rig rig(board, board_gains);
    rig.ready();
    rig.sample.drive_fault_axes = axis_bit(PITCH);
    rig.tick();
    rig.controller.enter_update();
    rig.controller.leave_update();
    rig.tick();
    equal("state", rig.output.state, State::FAULT);
    equal("stop reason", rig.output.stop_reason, Stop_Reason::FAULT);
}

void disarm_reaches_output()
{
    Rig rig(board, board_gains);
    rig.activate(Source::CAMERA);
    rig.controller.disarm();
    rig.controller.arm(Source::WEB);
    rig.tick();
    yes("one inhibited tick after disarm", inhibited(rig.output));
}

void duplicate_after_stop()
{
    Rig rig(board, board_gains);
    rig.activate();
    Command rate = rig.command(Mode::RATE, 100000, axis_bit(PITCH));
    rate.rate_rads[PITCH] = -1.0f;
    rig.tick(&rate);
    Command hold = rate;
    hold.mode = Mode::HOLD;
    rig.tick(&hold);
    equal("stop accepted", rig.output.command_result, Command_Result::ACCEPTED);
    for (int i = 0; i < 20; i++) {
        rig.tick();
    }
    rig.tick(&rate);
    equal("the superseded command is refused", rig.output.command_result, Command_Result::REPLAYED);
}

void incomplete_drive_table()
{
    Drive drives[2] = {{true, true}, {true, true}};
    Actuator_Ops partial = drive_ops;
    partial.fault = nullptr;
    Actuator_Group group;
    no("incomplete table refused", group.init({{&drives[0], &drive_ops}, {&drives[1], &partial}, {nullptr, nullptr}}));
    no("usable drive is inhibited", drives[0].on);
}

void slow_rate()
{
    Rig rig(board, board_gains);
    rig.sample.angle_rad[YAW] = -2.05f;
    rig.activate();
    Command command = rig.command(Mode::RATE, 2000000, axis_bit(YAW));
    command.rate_rads[YAW] = radians_from_siyi_counts(1);
    rig.tick(&command);
    const float start = rig.output.setpoint_rad[YAW];
    for (int i = 0; i < 1000; i++) {
        rig.tick();
    }
    near("0.1 deg/s for 1 s within 2%", deg_from_radians(rig.output.setpoint_rad[YAW] - start), 0.1, 0.002);
}

#if defined(GIMBAL_ALGORITHM_SERVO_MIN)
void continuous_servo()
{
    Profile profile = board;
    profile.axis[YAW].continuous = true;
    profile.axis[YAW].min_rad = profile.axis[YAW].max_rad = 0.0f;
    Rig rig(board, board_gains);
    const bool accepted = rig.controller.init(profile, board_gains) == Config_Error::NONE;
    rig.sample.angle_rad[YAW] = 0.5f;
    rig.activate();
    yes("rejected at startup or able to run", !accepted || rig.output.enabled_axes != 0);
}

// The servo lags its target by 0.05 rad when the rate command expires or the mode changes.
void servo_step(bool change)
{
    Rig rig(board, board_gains);
    rig.activate();
    Command rate = rig.command(Mode::RATE, 100000, axis_bit(PITCH));
    rate.rate_rads[PITCH] = -1.0f;
    rig.tick(&rate);
    for (int i = 0; i < 99; i++) {
        rig.sample.angle_rad[PITCH] = fminf(0.0f, rig.output.axis[PITCH].position_rad + 0.05f);
        rig.tick();
    }
    const float before = rig.output.axis[PITCH].position_rad;
    Command hold = rig.command(Mode::HOLD, 100000, axis_bit(PITCH));
    rig.tick(change ? &hold : nullptr);
    near("position demand moves at most rate_max in one tick", rig.output.axis[PITCH].position_rad - before, 0.0,
         board.axis[PITCH].rate_max_rads * 0.001f + 1e-6f);
}
void servo_step_mode() { servo_step(true); }
void servo_step_expiry() { servo_step(false); }
#endif

}  // namespace

int main()
{
    const Case cases[] = {
        {"REVIEW-SPARE-DRIVE", "failure of a fitted drive outside the profile", spare_drive},
        {"REVIEW-UPDATE-FAULTS", "faults during UPDATE_PENDING", update_faults},
        {"REVIEW-UPDATE-CONFIG", "update entry with a rejected profile", update_without_profile},
        {"REVIEW-UPDATE-REASON", "stop reason after leaving update", update_stop_reason},
        {"REVIEW-DISARM", "disarm then arm between two ticks", disarm_reaches_output},
        {"REVIEW-DUPLICATE", "duplicate of a stopped command", duplicate_after_stop},
        {"REVIEW-DRIVE-TABLE", "incomplete drive table", incomplete_drive_table},
        {"REVIEW-SLOW-RATE", "slowest SIYI rate near travel end", slow_rate},
#if defined(GIMBAL_ALGORITHM_SERVO_MIN)
        {"REVIEW-CONTINUOUS-SERVO", "continuous position servo", continuous_servo},
        {"REVIEW-SERVO-STEP", "mode change with servo lag", servo_step_mode},
        {"REVIEW-SERVO-EXPIRY", "rate expiry with servo lag", servo_step_expiry},
#endif
    };
    return run(cases);
}
