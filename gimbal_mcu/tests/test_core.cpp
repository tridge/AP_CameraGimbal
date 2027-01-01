// Requirements from docs/gimbal-mcu.md sections 2-4. Expected values come from the
// specification or hand calculation, never from running the controller.
#include "check.h"

#include "../core/units.h"
#include "../hal/actuator_group.h"

using namespace Gimbal;
using namespace Test;

unsigned Test::failures = 0;
const char *Test::requirement = "";
const char *Test::test_case = "";

namespace {

constexpr float HUGE_LIMIT = 1.0e6f;
// Valid but out of reach, for tests that hold a joint still or move it at will.
constexpr Axis_Protection UNUSED_PROTECTION = {1.0f, 100.0f, 1.0f, 100.0f, 100.0f, 100000000, 200.0f,
                                               100000000, 100.0f, 100000000, 0.0f, 0.0f, 0.0f, 0,
                                               1.0f, 1000, 2000, 1.0f, 101.0f, 2000, 200000000, 1.0f, 200000000};
constexpr double PI_D = 3.14159265358979323846;

// Limits chosen so each test sees only the limit it sets.
Profile bench_profile()
{
    Profile profile{};
    profile.name = "bench";
    profile.synthetic = true;
    profile.period_us = 1000;
    profile.period_min_us = 500;
    profile.period_max_us = 1500;
    profile.sample_age_max_us = 3000;
    profile.command_lifetime_max_us = 1000000;
    profile.lease_us = 2000000;
    for (Axis_Profile &axis : profile.axis) {
        axis = {true, false, Drive_Kind::TORQUE, INPUT_ANGLE | INPUT_RATE, -1.0f, 1.0f, 0.0f,
                0.1f, 10.0f, HUGE_LIMIT, 100.0f, 0.5f, 0.0f, UNUSED_PROTECTION};
    }
    return profile;
}

Gain_Set bench_gains(float kp = 1.0f, float ki = 0.0f, float kd = 0.0f)
{
    return {Algorithm_Id::PID_MIN, 1, 1, Numeric_Format::FLOAT32, 1000,
            {{kp, ki, kd}, {kp, ki, kd}, {kp, ki, kd}}};
}

void test_units()
{
    near("900 counts to rad", radians_from_siyi_counts(900), PI_D / 2, 1e-6);
    near("-900 counts to rad", radians_from_siyi_counts(-900), -PI_D / 2, 1e-6);
    near("900 counts to deg", deg_from_radians(radians_from_siyi_counts(900)), 90.0, 1e-5);
    near("-4500 cd to rad", radians_from_cd(-4500), -PI_D / 4, 1e-6);
    near("90 deg to rad", radians_from_deg(90.0f), PI_D / 2, 1e-6);
    equal<int>("0.06 deg rounds to 1 count", siyi_counts_from_radians(radians_from_deg(0.06f)), 1);
    equal<int>("-0.06 deg rounds to -1 count", siyi_counts_from_radians(radians_from_deg(-0.06f)), -1);
    equal<int>("0.04 deg rounds to 0", siyi_counts_from_radians(radians_from_deg(0.04f)), 0);
    unsigned wrong = 0;
    for (int counts = -3600; counts <= 3600; counts++) {
        wrong += siyi_counts_from_radians(radians_from_siyi_counts(static_cast<int16_t>(counts))) != counts;
    }
    for (int angle_cd = -32767; angle_cd <= 32767; angle_cd++) {
        wrong += cd_from_radians(radians_from_cd(static_cast<int16_t>(angle_cd))) != angle_cd;
    }
    equal("round trips wrong", wrong, 0U);
    equal<int>("count overflow saturates", siyi_counts_from_radians(100.0f), INT16_MAX);
    equal<int>("negative count overflow saturates", siyi_counts_from_radians(-100.0f), INT16_MIN);
    equal<int>("NaN becomes 0 counts", siyi_counts_from_radians(NAN), 0);
    near("1000 us to s", seconds_from_us(1000), 0.001, 1e-9);
    equal("5 ms to us", us_from_ms(5), uint64_t{5000});
}

void test_rate_integration()
{
    for (const double sign : {1.0, -1.0}) {
        Rig rig(bench_profile(), bench_gains());
        rig.activate();
        Command command = rig.command(Mode::RATE);
        for (float &rate : command.rate_rads) {
            rate = static_cast<float>(sign * PI_D);
        }
        rig.tick(&command);
        near("pi rad/s for 1000 us", rig.output.setpoint_rad[PITCH], sign * 0.00314159, 1e-7);
        rig.tick();
        near("second tick", rig.output.setpoint_rad[PITCH], sign * 0.00628319, 2e-7);
        rig.tick(nullptr, 1500);
        near("actual interval used", rig.output.setpoint_rad[PITCH], sign * 0.01099557, 3e-7);
    }
}

void test_arming()
{
    Controller blank;
    Output output;
    memset(&output, 0xff, sizeof(output));
    blank.step(1000, Sample{}, nullptr, output);
    yes("uninitialised inhibited", inhibited(output));
    equal("uninitialised fault", output.fault_bits, fault_bit(Fault::CONFIG));
    no("uninitialised clear refused", blank.clear_fault());
    no("uninitialised arm refused", blank.arm(Source::CAMERA));

    Rig rig(bench_profile(), bench_gains());
    equal("starts in BOOT", rig.controller.state(), State::BOOT);
    no("arm refused in BOOT", rig.controller.arm(Source::CAMERA));
    rig.tick();
    yes("first tick inhibited", inhibited(rig.output));
    equal("first tick enters CHECKS", rig.output.state, State::CHECKS);
    no("arm refused in CHECKS", rig.controller.arm(Source::CAMERA));
    rig.tick();
    equal("second tick enters READY", rig.output.state, State::READY);
    for (int i = 0; i < 20; i++) {
        rig.tick();
    }
    yes("never arms by itself", inhibited(rig.output) && rig.output.state == State::READY);
    no("arm needs a source", rig.controller.arm(Source::NONE));
    no("arm rejects unknown source", rig.controller.arm(static_cast<Source>(99)));

    rig.sample.angle_rad[YAW] = 0.25f;
    yes("arm accepted", rig.controller.arm(Source::WEB));
    yes("arm request changes nothing before a tick", rig.controller.state() == State::READY);
    rig.tick();
    equal<int>("all axes enabled together", rig.output.enabled_axes, ALL_AXES);
    near("pose latched", rig.output.setpoint_rad[YAW], 0.25, 0);
    near("no torque at latched pose", rig.output.axis[YAW].torque_nm, 0, 0);
    yes("torque kind", rig.output.axis[YAW].kind == Drive_Kind::TORQUE);
    equal("armer owns lease", rig.output.lease_source, Source::WEB);

    rig.controller.disarm();
    rig.tick();
    yes("disarm inhibits", inhibited(rig.output) && rig.output.state == State::READY);
    equal("disarm reason", rig.output.stop_reason, Stop_Reason::DISARMED);
    rig.controller.arm(Source::WEB);
    rig.controller.disarm();
    rig.tick();
    yes("disarm outranks a pending arm", inhibited(rig.output));
}

struct Bad_Input {
    const char *name;
    Fault fault;
    void (*apply)(Rig &rig, uint8_t axis);  // called with the next tick's time already set
};

const Bad_Input BAD_INPUTS[] = {
    {"stale", Fault::SAMPLE_STALE, [](Rig &rig, uint8_t) {
         // Repeat the previous timestamp until it is 3001 us old.
         rig.sample.time_us -= 3001; }},
    {"future", Fault::SAMPLE_FUTURE, [](Rig &rig, uint8_t) { rig.sample.time_us += 1; }},
    {"invalid axis", Fault::AXIS_INVALID, [](Rig &rig, uint8_t axis) {
         rig.sample.valid_axes = static_cast<uint8_t>(rig.sample.valid_axes & ~axis_bit(axis)); }},
    {"NaN angle", Fault::NON_FINITE, [](Rig &rig, uint8_t axis) { rig.sample.angle_rad[axis] = NAN; }},
    {"infinite rate", Fault::NON_FINITE, [](Rig &rig, uint8_t axis) { rig.sample.rate_rads[axis] = -INFINITY; }},
    {"out of travel", Fault::OUT_OF_TRAVEL, [](Rig &rig, uint8_t axis) { rig.sample.angle_rad[axis] = -1.2f; }},
    {"overspeed", Fault::OVERSPEED, [](Rig &rig, uint8_t axis) { rig.sample.rate_rads[axis] = 101.0f; }},
    {"drive fault", Fault::DRIVE, [](Rig &rig, uint8_t axis) { rig.sample.drive_fault_axes = axis_bit(axis); }},
};

void test_bad_samples()
{
    for (const Bad_Input &bad : BAD_INPUTS) {
        for (uint8_t axis = 0; axis < AXIS_COUNT; axis++) {
            Rig rig(bench_profile(), bench_gains());
            rig.activate();
            rig.sample.angle_rad[PITCH] = 0.01f;  // nonzero demand before the failure
            rig.tick();
            yes("healthy control stays enabled", rig.output.enabled_axes == ALL_AXES &&
                                                     rig.output.axis[PITCH].torque_nm != 0.0f);
            const Sample good = rig.sample;
            rig.now_us += 1000;
            rig.sample.time_us = rig.now_us;
            bad.apply(rig, axis);
            rig.step();
            yes(bad.name, inhibited(rig.output) && rig.output.state == State::FAULT);
            yes("cause recorded", (rig.output.fault_bits & fault_bit(bad.fault)) != 0);
            equal("fault time", rig.output.fault_time_us, rig.now_us);

            rig.sample = good;
            rig.tick();
            rig.tick();
            yes("fault latches after recovery", inhibited(rig.output) && rig.output.state == State::FAULT);
            no("arm refused in FAULT", rig.controller.arm(Source::CAMERA));
            rig.controller.disarm();
            equal("disarm does not clear a fault", rig.controller.state(), State::FAULT);
            yes("explicit clear", rig.controller.clear_fault());
            rig.tick();
            yes("clear returns to READY only", inhibited(rig.output) && rig.output.state == State::READY);
            rig.tick();
            yes("still inhibited without a new arm", inhibited(rig.output));
            yes("new arm", rig.controller.arm(Source::CAMERA));
            rig.tick();
            equal<int>("recovered", rig.output.enabled_axes, ALL_AXES);
        }
    }
}

void test_sample_boundaries()
{
    Rig rig(bench_profile(), bench_gains());
    rig.activate();
    const uint64_t held_us = rig.sample.time_us;
    for (int age_ms = 1; age_ms <= 3; age_ms++) {
        rig.now_us += 1000;
        rig.sample.time_us = held_us;
        rig.step();
    }
    equal<int>("age equal to the limit accepted", rig.output.enabled_axes, ALL_AXES);
    rig.now_us += 1000;
    rig.step();
    equal("age beyond the limit", rig.output.fault_bits, fault_bit(Fault::SAMPLE_STALE));

    Rig reversed(bench_profile(), bench_gains());
    reversed.activate();
    reversed.now_us += 1000;
    reversed.sample.time_us -= 1;
    reversed.step();
    yes("reversed sample inhibits", inhibited(reversed.output));
    equal("reversed sample fault", reversed.output.fault_bits, fault_bit(Fault::SAMPLE_REVERSED));

    // A sample time later than now must not wrap into a large age or a small one.
    Rig future(bench_profile(), bench_gains());
    future.activate();
    future.now_us += 1000;
    future.sample.time_us = UINT64_MAX;
    future.step();
    equal("far future fault", future.output.fault_bits, fault_bit(Fault::SAMPLE_FUTURE));

    Rig checks(bench_profile(), bench_gains());
    checks.tick();
    checks.sample.angle_rad[ROLL] = NAN;
    checks.tick();
    equal("bad sample in CHECKS faults", checks.output.state, State::FAULT);
}

void test_time()
{
    struct { const char *name; uint32_t period_us; Fault fault; } const cases[] = {
        {"shortest period", 500, Fault::NONE},
        {"below shortest", 499, Fault::TIME_EARLY},
        {"longest period", 1500, Fault::NONE},
        {"missed deadline", 1501, Fault::DEADLINE_MISSED},
        {"repeated time", 0, Fault::TIME_REVERSED},
    };
    for (const auto &item : cases) {
        Rig rig(bench_profile(), bench_gains());
        rig.activate();
        Command command = rig.command(Mode::RATE);
        command.rate_rads[YAW] = 1.0f;
        rig.tick(&command);
        rig.tick(nullptr, item.period_us);
        equal(item.name, rig.output.fault_bits, fault_bit(item.fault));
        equal("inhibited exactly when faulted", inhibited(rig.output), item.fault != Fault::NONE);
        equal("missed deadline count", rig.controller.counters().missed_deadlines,
              item.fault == Fault::DEADLINE_MISSED ? 1U : 0U);
    }

    Rig rig(bench_profile(), bench_gains(), 1000000);
    rig.activate();
    rig.now_us = 1000;  // reboot of the time source
    rig.sample.time_us = 1000;
    rig.step();
    yes("reversed time inhibits", inhibited(rig.output));
    yes("reversed time fault", (rig.output.fault_bits & fault_bit(Fault::TIME_REVERSED)) != 0);
    rig.controller.clear_fault();
    rig.tick();
    equal("recovers on the new time base", rig.output.state, State::READY);

    // Four ticks fit below the largest time. The next addition wraps.
    Rig wrap(bench_profile(), bench_gains(), UINT64_MAX - 4500);
    wrap.activate();
    Command command = wrap.command(Mode::HOLD);
    wrap.tick(&command);
    equal("command near the end of time has a wrapped expiry", wrap.output.command_result,
          Command_Result::BAD_LIFETIME);
    equal<int>("still controlled near the end of time", wrap.output.enabled_axes, ALL_AXES);
    wrap.tick();
    yes("clock wrap inhibits", inhibited(wrap.output));
    yes("clock wrap fault", (wrap.output.fault_bits & fault_bit(Fault::TIME_REVERSED)) != 0);
}

void test_fault_priority()
{
    Rig rig(bench_profile(), bench_gains());
    rig.activate();
    rig.sample.angle_rad[ROLL] = NAN;
    rig.sample.drive_fault_axes = axis_bit(YAW);
    rig.controller.arm(Source::CAMERA);
    Command command = rig.command(Mode::RATE);
    rig.tick(&command, 1501);
    equal("all causes kept", rig.output.fault_bits,
          fault_bit(Fault::DEADLINE_MISSED) | fault_bit(Fault::NON_FINITE) | fault_bit(Fault::DRIVE));
    equal("highest priority named", rig.output.primary_fault, Fault::DEADLINE_MISSED);
    equal("fault outranks command", rig.output.command_result, Command_Result::NOT_ACTIVE);
    const uint64_t first_us = rig.output.fault_time_us;
    rig.tick(nullptr, 100);
    yes("later cause added", (rig.output.fault_bits & fault_bit(Fault::TIME_EARLY)) != 0);
    equal("first cause kept", rig.output.primary_fault, Fault::DEADLINE_MISSED);
    equal("first time kept", rig.output.fault_time_us, first_us);
    rig.controller.clear_fault();
    rig.tick();
    equal("clear does not hide a persistent fault", rig.output.state, State::FAULT);

    equal("init resets", rig.controller.init(bench_profile(), bench_gains()), Config_Error::NONE);
    equal("reset state", rig.controller.state(), State::BOOT);
    equal("reset counters", rig.controller.counters().ticks, 0U);
    rig.sample = Sample{};
    rig.sample.valid_axes = ALL_AXES;
    rig.tick();
    equal("reset clears faults", rig.output.fault_bits, 0U);

    Gain_Set bad = bench_gains();
    bad.algorithm_version = 2;
    equal("bad init", rig.controller.init(bench_profile(), bad), Config_Error::GAIN_IDENTITY);
    rig.tick();
    yes("failed init leaves nothing armed", inhibited(rig.output) && rig.output.state == State::FAULT);
}

void test_rate_expiry()
{
    Rig rig(bench_profile(), bench_gains());
    rig.activate();
    Command command = rig.command(Mode::RATE, 3000);
    command.rate_rads[PITCH] = 2.0f;
    rig.tick(&command);  // 2 mrad
    rig.tick();          // 4 mrad
    rig.tick();          // 6 mrad, last tick before expiry
    near("integrates until expiry", rig.output.setpoint_rad[PITCH], 0.006, 1e-7);
    rig.sample.angle_rad[PITCH] = 0.005f;
    rig.sample.rate_rads[PITCH] = 2.0f;
    for (int i = 0; i < 50; i++) {
        rig.tick();
        if (i == 0 || i == 49) {
            near("stopped where the setpoint was", rig.output.setpoint_rad[PITCH], 0.006, 1e-7);
            near("setpoint speed is zero", rig.output.setpoint_rads[PITCH], 0, 0);
        }
    }
    equal<int>("lease still holds the pose", rig.output.enabled_axes, ALL_AXES);
    rig.tick(&command);
    equal("expired command refused", rig.output.command_result, Command_Result::EXPIRED);
    near("expired command does not move", rig.output.setpoint_rad[PITCH], 0.006, 1e-7);
}

void test_lease_expiry()
{
    Profile profile = bench_profile();
    profile.lease_us = 10000;
    profile.command_lifetime_max_us = 10000;
    Rig rig(profile, bench_gains());
    rig.activate();
    for (int i = 0; i < 9; i++) {
        rig.tick();
    }
    equal<int>("armed until the lease ends", rig.output.enabled_axes, ALL_AXES);
    Command late = rig.command(Mode::RATE, 5000);
    late.rate_rads[YAW] = 1.0f;
    rig.tick(&late);
    yes("lease expiry inhibits in its tick", inhibited(rig.output) && rig.output.state == State::READY);
    equal("lease expiry reason", rig.output.stop_reason, Stop_Reason::LEASE_EXPIRED);
    equal("same-tick command cannot revive it", rig.output.command_result, Command_Result::NOT_ACTIVE);
    equal("lease expiry is not a fault", rig.output.fault_bits, 0U);
    Command fresh = rig.command(Mode::RATE, 5000);
    rig.tick(&fresh);
    yes("link recovery does not rearm", inhibited(rig.output));
    rig.controller.arm(Source::CAMERA);
    rig.tick(&fresh);
    equal("request older than the arm refused", rig.output.command_result, Command_Result::REPLAYED);
    equal<int>("rearmed", rig.output.enabled_axes, ALL_AXES);

    Rig kept(profile, bench_gains());
    kept.activate();
    Command rate = kept.command(Mode::RATE, 5000);
    rate.rate_rads[YAW] = 1.0f;
    kept.tick(&rate);
    for (int i = 0; i < 40; i++) {
        Command alive = kept.command(Mode::KEEP_ALIVE, 1000);
        kept.tick(&alive);
    }
    equal<int>("keep-alive extends the lease", kept.output.enabled_axes, ALL_AXES);
    near("keep-alive does not extend motion", kept.output.setpoint_rads[YAW], 0, 0);
}

void test_ownership()
{
    Rig rig(bench_profile(), bench_gains());
    rig.activate(Source::CAMERA);
    Command camera = rig.command(Mode::RATE);
    camera.rate_rads[PITCH] = 1.0f;
    camera.rate_rads[YAW] = 1.0f;
    rig.tick(&camera);
    Command web = rig.command(Mode::RATE);
    web.source = Source::WEB;
    web.rate_rads[PITCH] = -1.0f;
    web.axes = axis_bit(PITCH);
    rig.tick(&web);
    equal("competitor refused", rig.output.command_result, Command_Result::LEASE_HELD);
    near("owner keeps control", rig.output.setpoint_rads[PITCH], 1.0, 1e-6);
    web.mode = Mode::KEEP_ALIVE;
    rig.tick(&web);
    equal("competitor keep-alive refused", rig.output.command_result, Command_Result::LEASE_HELD);
    web = rig.command(Mode::RATE);
    web.source = Source::WEB;
    web.rate_rads[PITCH] = -1.0f;
    web.axes = axis_bit(PITCH);
    web.takeover = true;
    rig.tick(&web);
    equal("takeover accepted", rig.output.command_result, Command_Result::ACCEPTED);
    equal("new owner", rig.output.lease_source, Source::WEB);
    near("takeover continues from the setpoint", rig.output.setpoint_rad[PITCH], 0.002, 1e-7);
    near("previous owner's other axis stops", rig.output.setpoint_rads[YAW], 0, 0);
    camera.takeover = true;
    rig.tick(&camera);
    equal("replayed takeover refused", rig.output.command_result, Command_Result::REPLAYED);
    equal("rejections counted", rig.controller.counters().rejected_commands, 3U);
}

void test_bad_commands()
{
    struct { const char *name; Command_Result result; void (*apply)(Command &command); } const cases[] = {
        {"healthy control", Command_Result::ACCEPTED, [](Command &) {}},
        {"future", Command_Result::FUTURE, [](Command &c) { c.receipt_us++; c.expiry_us++; }},
        {"expiry before receipt", Command_Result::BAD_LIFETIME, [](Command &c) { c.expiry_us = c.receipt_us - 1; }},
        {"too long", Command_Result::BAD_LIFETIME, [](Command &c) { c.expiry_us = c.receipt_us + 1000001; }},
        {"no source", Command_Result::BAD_SOURCE, [](Command &c) { c.source = Source::NONE; }},
        {"unknown mode", Command_Result::BAD_MODE, [](Command &c) { c.mode = static_cast<Mode>(77); }},
        {"earth without attitude", Command_Result::BAD_FRAME, [](Command &c) { c.frame = Frame::EARTH; }},
        {"no axes", Command_Result::BAD_AXES, [](Command &c) { c.axes = 0; }},
        {"unknown axis", Command_Result::BAD_AXES, [](Command &c) { c.axes = 0x0f; }},
        {"NaN rate", Command_Result::BAD_TARGET, [](Command &c) { c.rate_rads[YAW] = NAN; }},
        {"infinite rate", Command_Result::BAD_TARGET, [](Command &c) { c.rate_rads[ROLL] = INFINITY; }},
        {"unused NaN ignored", Command_Result::ACCEPTED, [](Command &c) { c.axes = axis_bit(PITCH); c.rate_rads[YAW] = NAN; }},
    };
    for (const auto &item : cases) {
        Rig rig(bench_profile(), bench_gains());
        rig.activate();
        Command first = rig.command(Mode::RATE);
        first.rate_rads[PITCH] = 0.5f;
        rig.tick(&first);
        Command next = rig.command(Mode::RATE);
        next.rate_rads[PITCH] = -0.5f;
        item.apply(next);
        rig.tick(&next);
        equal(item.name, rig.output.command_result, item.result);
        near("refused command changes nothing", rig.output.setpoint_rads[PITCH],
             item.result == Command_Result::ACCEPTED ? -0.5 : 0.5, 1e-6);
        equal<int>("prior lease remains", rig.output.enabled_axes, ALL_AXES);
    }
    Rig rig(bench_profile(), bench_gains());
    rig.activate();
    Command angle = rig.command(Mode::ANGLE);
    angle.angle_rad[YAW] = 1.0e30f;
    rig.tick(&angle);
    equal("absurd angle refused", rig.output.command_result, Command_Result::BAD_TARGET);
}

void test_saturation()
{
    for (const float sign : {1.0f, -1.0f}) {
        Rig rig(bench_profile(), bench_gains(1000.0f));
        rig.activate();
        Command command = rig.command(Mode::ANGLE);
        command.angle_rad[YAW] = sign * 0.5f;
        rig.tick(&command);
        near("torque limit reached", rig.output.axis[YAW].torque_nm, sign * 0.5f, 0);
        equal<int>("saturated axis reported", rig.output.saturated_axes, axis_bit(YAW));
        near("other axes quiet", rig.output.axis[PITCH].torque_nm, 0, 0);
        equal("saturated ticks", rig.controller.counters().saturated_ticks, 1U);
        rig.sample.angle_rad[YAW] = rig.output.setpoint_rad[YAW];
        Command hold = rig.command(Mode::HOLD);
        rig.tick(&hold);
        near("released", rig.output.axis[YAW].torque_nm, 0, 1e-3);
        equal<int>("saturation clears", rig.output.saturated_axes, 0);
    }
}

// The controller must hand its error, rate and interval to the C11 reference unchanged.
void test_reference_pid()
{
    Rig rig(bench_profile(), bench_gains(0.7f, 3.0f, 0.02f));
    rig.activate();
    axis_pid reference = {0.7f, 3.0f, 0.02f, 0.5f, 0.0f};
    unsigned wrong = 0;
    for (int i = 0; i < 400; i++) {
        rig.sample.angle_rad[ROLL] = 0.3f * sinf(static_cast<float>(i) * 0.05f);
        rig.sample.rate_rads[ROLL] = 2.0f * cosf(static_cast<float>(i) * 0.03f);
        rig.tick();
        float torque_nm = 0.0f;
        axis_pid_step(&reference, 0.0f - rig.sample.angle_rad[ROLL], rig.sample.rate_rads[ROLL],
                      0.001f, &torque_nm);
        wrong += rig.output.axis[ROLL].torque_nm != torque_nm;
    }
    equal("ticks differing from axis_pid.c", wrong, 0U);

    // 10 ticks of 0.1 rad at 3 N m/(rad s) accumulate 0.003 N m.
    Rig integral(bench_profile(), bench_gains(0.0f, 3.0f));
    integral.activate();
    integral.sample.angle_rad[ROLL] = -0.1f;
    for (int i = 0; i < 10; i++) {
        integral.tick();
    }
    near("integral torque", integral.output.axis[ROLL].torque_nm, 0.003, 1e-8);
    integral.controller.disarm();
    integral.tick();
    integral.controller.arm(Source::CAMERA);
    integral.tick();
    near("disarm clears the integrator", integral.output.axis[ROLL].torque_nm, 0, 0);
}

void test_trajectory_limits()
{
    Profile profile = bench_profile();
    for (Axis_Profile &axis : profile.axis) {
        axis.rate_max_rads = 1.0f;
        axis.accel_max_radss = 10.0f;
    }
    // Rest to rest over 0.5 rad at 10 rad/s2 and 1 rad/s takes 0.1 s of ramps plus
    // 0.4 s of cruise, 0.6 s in total.
    for (const double sign : {1.0, -1.0}) {
        Rig rig(profile, bench_gains());
        rig.activate();
        Command command = rig.command(Mode::ANGLE, 1000000);
        command.angle_rad[PITCH] = static_cast<float>(sign * 0.5);
        double last_rate = 0, worst_rate = 0, worst_accel = 0, worst_angle = 0;
        int arrival = 0;
        for (int i = 1; i <= 700; i++) {
            rig.tick(i == 1 ? &command : nullptr);
            const double rate = static_cast<double>(rig.output.setpoint_rads[PITCH]);
            worst_rate = fmax(worst_rate, fabs(rate));
            worst_accel = fmax(worst_accel, fabs(rate - last_rate) / 0.001);
            worst_angle = fmax(worst_angle, sign * static_cast<double>(rig.output.setpoint_rad[PITCH]));
            last_rate = rate;
            if (!arrival && fabs(sign * 0.5 - static_cast<double>(rig.output.setpoint_rad[PITCH])) < 1e-4) {
                arrival = i;
            }
            if (i == 50) {
                near("speed after 50 ms", rate, sign * 0.5, 1e-4);
            }
        }
        near("peak speed", worst_rate, 1.0, 1e-5);
        near("peak acceleration", worst_accel, 10.0, 0.01);
        near("no overshoot", worst_angle, 0.5, 1e-5);
        near("arrival tick", arrival, 600, 10);
        near("final angle", rig.output.setpoint_rad[PITCH], sign * 0.5, 1e-6);
    }

    Rig rig(profile, bench_gains());
    rig.activate();
    Command command = rig.command(Mode::ANGLE, 1000000);
    command.angle_rad[YAW] = 9.0f;
    rig.tick(&command);
    for (int i = 0; i < 600; i++) {
        Command rate = rig.command(Mode::RATE);
        rate.rate_rads[PITCH] = -50.0f;
        rig.tick(&rate);
        rig.sample.angle_rad[PITCH] = rig.output.setpoint_rad[PITCH];
    }
    near("rate clamped", rig.output.setpoint_rads[PITCH], -1.0, 1e-5);
    for (int i = 0; i < 1000; i++) {
        Command rate = rig.command(Mode::RATE);
        rate.rate_rads[PITCH] = -50.0f;
        rig.tick(&rate);
    }
    near("stops at the travel limit", rig.output.setpoint_rad[PITCH], -1.0, 1e-4);
    near("at rest on the limit", rig.output.setpoint_rads[PITCH], 0, 1e-3);
}

void test_mode_change()
{
    Profile profile = bench_profile();
    for (Axis_Profile &axis : profile.axis) {
        axis.accel_max_radss = 10.0f;
    }
    Rig rig(profile, bench_gains());
    rig.activate();
    Command angle = rig.command(Mode::ANGLE, 1000000);
    angle.angle_rad[YAW] = 0.9f;
    rig.tick(&angle);
    for (int i = 0; i < 200; i++) {
        rig.tick();
    }
    yes("setpoint has left the blocked joint", rig.output.setpoint_rad[YAW] > 0.1f);
    // The joint lags far behind. No demand may jump to it: 10 rad/s, 10 rad/s2 and 1 N m/rad
    // allow 10 mrad, 10 mrad/s and 10 mN m in one tick.
    rig.sample.angle_rad[YAW] = 0.02f;
    rig.tick();
    Output before = rig.output;
    const auto smooth = [&](const char *name) {
        near(name, rig.output.setpoint_rad[YAW], before.setpoint_rad[YAW], 0.01);
        near(name, rig.output.setpoint_rads[YAW], before.setpoint_rads[YAW], 0.01001);
        near(name, rig.output.axis[YAW].torque_nm, before.axis[YAW].torque_nm, 0.01);
        before = rig.output;
    };
    Command rate = rig.command(Mode::RATE);
    rate.rate_rads[YAW] = 0.3f;
    rig.tick(&rate);
    smooth("angle to rate");
    Command centre = rig.command(Mode::RECENTER, 1000000);
    rig.tick(&centre);
    smooth("rate to recenter");
    for (int i = 0; i < 900; i++) {
        rig.sample.angle_rad[YAW] = rig.output.setpoint_rad[YAW];
        rig.tick();
    }
    near("recenter arrives", rig.output.setpoint_rad[YAW], 0, 1e-6);
}

void test_continuous_yaw()
{
    Profile profile = bench_profile();
    profile.axis[YAW].continuous = true;
    profile.axis[YAW].min_rad = 0.0f;
    profile.axis[YAW].max_rad = 0.0f;
    Rig rig(profile, bench_gains());
    rig.sample.angle_rad[YAW] = 3.0f;
    rig.activate();
    Command command = rig.command(Mode::ANGLE, 1000000);
    command.angle_rad[YAW] = -3.0f;
    for (int i = 0; i < 20; i++) {
        rig.tick(i ? nullptr : &command);
    }
    // 2 pi - 6 = 0.283185 rad the short way, through +/- pi.
    yes("moves the short way", rig.output.axis[YAW].torque_nm > 0.0f);
    for (int i = 0; i < 100; i++) {
        rig.tick();
    }
    near("wraps to the target", rig.output.setpoint_rad[YAW], -3.0, 1e-5);
    near("error uses the short way", rig.output.axis[YAW].torque_nm, 0.283185, 1e-4);
    Command limited = rig.command(Mode::ANGLE, 1000000);
    limited.angle_rad[PITCH] = 3.0f;
    limited.angle_rad[YAW] = -3.0f;
    for (int i = 0; i < 300; i++) {
        rig.tick(i ? nullptr : &limited);
    }
    near("limited axis clamps instead", rig.output.setpoint_rad[PITCH], 1.0, 1e-5);
}

void test_update()
{
    Rig rig(bench_profile(), bench_gains());
    rig.activate();
    no("update refused while active", rig.controller.enter_update());
    rig.controller.disarm();
    yes("update after disarm", rig.controller.enter_update());
    Command command = rig.command(Mode::RATE);
    rig.tick(&command);
    yes("update inhibited", inhibited(rig.output) && rig.output.state == State::UPDATE_PENDING);
    equal("motion discarded", rig.output.command_result, Command_Result::NOT_ACTIVE);
    no("arm refused in update", rig.controller.arm(Source::CAMERA));
    rig.tick(nullptr, 900000);
    yes("long flash pause tolerated", inhibited(rig.output) && rig.output.fault_bits == 0);
    yes("leave update", rig.controller.leave_update());
    rig.tick();
    equal("leaving repeats the checks", rig.output.state, State::READY);

    rig.sample.angle_rad[YAW] = NAN;
    rig.tick();
    yes("update allowed from fault", rig.controller.enter_update());
    rig.tick();
    equal("diagnostics preserved", rig.output.fault_bits, fault_bit(Fault::NON_FINITE));
    rig.controller.leave_update();
    equal("failed entry returns to FAULT", rig.controller.state(), State::FAULT);
}

// One scripted run with varied commands and a fault near the end.
void scripted_tick(Rig &rig, int i, float scale)
{
    rig.sample.angle_rad[PITCH] = scale * 0.2f * sinf(static_cast<float>(i) * 0.02f);
    rig.sample.rate_rads[YAW] = scale * 0.1f;
    Command command = rig.command(i % 90 < 45 ? Mode::RATE : Mode::ANGLE, 20000);
    command.rate_rads[YAW] = scale;
    command.angle_rad[PITCH] = -0.4f * scale;
    if (i == 450) {
        rig.sample.angle_rad[ROLL] = NAN;
    }
    rig.tick(i % 30 == 0 ? &command : nullptr, 1000 + static_cast<uint32_t>(i % 7) * 50);
}

bool same(const Output &a, const Output &b)
{
    bool equal_outputs = a.enabled_axes == b.enabled_axes && a.state == b.state &&
                         a.fault_bits == b.fault_bits && a.command_result == b.command_result &&
                         a.saturated_axes == b.saturated_axes;
    for (uint8_t axis = 0; axis < AXIS_COUNT; axis++) {
        equal_outputs = equal_outputs && a.axis[axis].torque_nm == b.axis[axis].torque_nm &&
                        a.setpoint_rad[axis] == b.setpoint_rad[axis];
    }
    return equal_outputs;
}

void test_replay_and_instances()
{
    const Gain_Set gains = bench_gains(0.7f, 3.0f, 0.02f);
    Rig first(bench_profile(), gains), replay(bench_profile(), gains);
    Rig left(bench_profile(), gains), right(bench_profile(), gains), alone(bench_profile(), gains);
    for (Rig *rig : {&first, &replay, &left, &right, &alone}) {
        rig->activate();
    }
    unsigned replay_wrong = 0, left_wrong = 0, right_wrong = 0, distinct = 0;
    for (int i = 0; i < 500; i++) {
        scripted_tick(first, i, 1.0f);
        scripted_tick(alone, i, -0.5f);
        scripted_tick(left, i, 1.0f);
        scripted_tick(right, i, -0.5f);
        scripted_tick(replay, i, 1.0f);
        replay_wrong += !same(first.output, replay.output);
        left_wrong += !same(first.output, left.output);
        right_wrong += !same(alone.output, right.output);
        distinct += !same(left.output, right.output);
    }
    equal("replay differs", replay_wrong, 0U);
    equal("interleaved left differs", left_wrong, 0U);
    equal("interleaved right differs", right_wrong, 0U);
    yes("negative control: the instances do differ", distinct > 400);
    equal("script reached its fault", first.output.state, State::FAULT);
}

struct Fake_Drive {
    bool enabled{};
    bool broken{};
    unsigned applied{};
    float torque_nm{};
};

Fake_Drive &drive(void *context) { return *static_cast<Fake_Drive *>(context); }

const Actuator_Ops FAKE_OPS = {
    [](void *) { return Actuator_Limits{Drive_Kind::TORQUE, -0.5f, 0.5f}; },
    [](void *context) { drive(context).enabled = false; return Status::OK; },
    [](void *context) { drive(context).enabled = true; return Status::OK; },
    [](void *context, const Axis_Output &demand) {
        Fake_Drive &self = drive(context);
        self.applied++;
        self.torque_nm = demand.torque_nm;
        return self.broken ? Status::FAILED : Status::OK;
    },
    [](void *context, uint64_t &time_us) { time_us = 0; return drive(context).broken ? Status::FAILED : Status::OK; },
};

void test_actuator_group()
{
    Fake_Drive drives[AXIS_COUNT];
    for (Fake_Drive &item : drives) {
        item.enabled = true;
    }
    Actuator_Group group;
    yes("group ready", group.init({{&drives[0], &FAKE_OPS}, {&drives[1], &FAKE_OPS}, {&drives[2], &FAKE_OPS}}));
    no("starts inhibited", drives[0].enabled || drives[1].enabled || drives[2].enabled);

    Output output{};
    output.enabled_axes = ALL_AXES;
    for (Axis_Output &axis : output.axis) {
        axis = {Drive_Kind::TORQUE, 0.25f, 0.0f, 0.0f, 0.0f};
    }
    equal<int>("healthy apply", group.apply(output), 0);
    yes("all enabled", drives[0].enabled && drives[1].enabled && drives[2].enabled);
    near("demand delivered", drives[2].torque_nm, 0.25, 0);

    Output partial = output;
    partial.enabled_axes = axis_bit(PITCH);
    group.apply(partial);
    yes("unused channels disabled", !drives[ROLL].enabled && drives[PITCH].enabled && !drives[YAW].enabled);

    group.apply(output);
    drives[YAW].broken = true;
    equal<int>("failure reported", group.apply(output), axis_bit(YAW));
    no("one failure inhibits every drive", drives[0].enabled || drives[1].enabled || drives[2].enabled);
    drives[YAW].broken = false;

    const unsigned before = drives[ROLL].applied;
    Output wrong = output;
    wrong.axis[PITCH].kind = Drive_Kind::POSITION;
    equal<int>("torque never reinterpreted", group.apply(wrong), axis_bit(PITCH));
    wrong.axis[PITCH].kind = Drive_Kind::VOLTAGE;
    equal<int>("torque never used as voltage", group.apply(wrong), axis_bit(PITCH));
    wrong = output;
    wrong.axis[YAW].torque_nm = 0.6f;
    equal<int>("demand beyond the drive limit", group.apply(wrong), axis_bit(YAW));
    wrong.axis[YAW].torque_nm = NAN;
    equal<int>("NaN demand", group.apply(wrong), axis_bit(YAW));
    equal("nothing applied from a bad set", drives[ROLL].applied, before);

    Actuator_Ops incomplete = FAKE_OPS;
    incomplete.inhibit = nullptr;
    no("incomplete table refused", group.init({{&drives[0], &incomplete}, {}, {}}));
    equal<int>("a refused group drives nothing", group.apply(output), ALL_AXES);
}

// Protection in isolation. One joint is scripted, so each expected tick is countable.
Profile guarded_profile()
{
    Profile profile = bench_profile();
    for (Axis_Profile &axis : profile.axis) {
        // 10% demand, 50 mrad of travel, half the speed; held 20 mrad within 5 mrad for 50 ms;
        // tracking 400 mrad for 100 ms; 30 mrad of speed error within 50 ms.
        axis.protection = {0.1f, 0.05f, 0.5f, 0.02f, 0.005f, 50000, 0.4f, 100000, 0.03f, 50000, 0.0f, 0.0f, 0.0f, 0,
                           0.35f, 5000, 150000, 0.4f, 0.05f, 20000, 60000000, 1.0f, 60000000};
    }
    return profile;
}

// Move one joint at a fixed speed until something trips. Returns the tick, or 0.
int ticks_to_fault(Rig &rig, uint8_t axis, float rate_rads, int limit)
{
    for (int i = 1; i <= limit; i++) {
        rig.sample.rate_rads[axis] = rate_rads;
        rig.sample.angle_rad[axis] += rate_rads * 0.001f;
        rig.tick();
        if (rig.output.state == State::FAULT) {
            return i;
        }
    }
    return 0;
}

// Protection against a damped inertia of 0.0002 kg m2 on a 0.02 N m drive, 100 rad/s2 at
// full demand. gain -1 is a reversed motor. push_nm acts from outside.
struct Plant_Rig : Rig {
    float gain[AXIS_COUNT]{1.0f, 1.0f, 1.0f};
    float push_nm[AXIS_COUNT]{};
    bool held[AXIS_COUNT]{};

    Plant_Rig() : Rig(plant_profile(), bench_gains(0.16f, 0.005f, 0.009f)) {}

    static Profile plant_profile()
    {
        Profile profile = bench_profile();
        profile.lease_us = 1000000000;
        for (Axis_Profile &axis : profile.axis) {
            axis.rate_max_rads = 1.0f;
            axis.accel_max_radss = 20.0f;
            axis.torque_max_nm = 0.02f;
            // 25% demand, 17 mrad of travel; held at 26 mrad within 9 mrad for 300 ms; far at
            // 260 mrad for 200 ms; no start-up check; 40% demand when degraded.
            axis.protection = {0.25f, 0.0175f, 0.5f, 0.026f, 0.0087f, 300000, 0.26f, 200000, 0.105f, 100000,
                               0.0f, 0.0f, 0.0f, 0, 0.35f, 5000, 150000, 0.4f, 0.052f, 200000, 60000000,
                               0.38f, 174000000};
        }
        return profile;
    }

    void run(int ticks, const Command *first = nullptr)
    {
        for (int i = 0; i < ticks; i++) {
            tick(i ? nullptr : first);
            for (uint8_t axis = 0; axis < AXIS_COUNT; axis++) {
                float &rate = sample.rate_rads[axis];
                const float torque_nm = gain[axis] * output.axis[axis].torque_nm + push_nm[axis];
                rate = held[axis] ? 0.0f : rate + (torque_nm - 0.0004f * rate) / 0.0002f * 0.001f;
                sample.angle_rad[axis] += rate * 0.001f;
                if (fabsf(sample.angle_rad[axis]) > 1.0f) {  // travel stop
                    sample.angle_rad[axis] = copysignf(1.0f, sample.angle_rad[axis]);
                    rate = 0.0f;
                }
            }
        }
    }
};

void test_reversed_or_pushed()
{
    for (uint8_t axis = 0; axis < AXIS_COUNT; axis++) {
        for (const float sign : {1.0f, -1.0f}) {
            Plant_Rig reversed;
            reversed.activate();
            reversed.gain[axis] = -1.0f;
            reversed.sample.rate_rads[axis] = sign * 0.3f;
            reversed.run(300);
            equal("reversed motor latches", reversed.output.fault_bits, fault_bit(Fault::OPPOSED));
            yes("reversed motor inhibits all", inhibited(reversed.output));

            // Stronger than the motor, so the joint is driven against full demand.
            Plant_Rig pushed;
            pushed.activate();
            pushed.push_nm[axis] = sign * 0.03f;
            pushed.run(300);
            equal("a stronger push does not latch", pushed.output.fault_bits, 0U);
            equal<int>("still trying", pushed.output.enabled_axes, ALL_AXES);
            yes("the push really won", fabsf(pushed.sample.angle_rad[axis]) > 0.5f);

            // Both at once: the drive adds to a push of a quarter of its strength.
            Plant_Rig both;
            both.activate();
            both.gain[axis] = -1.0f;
            both.push_nm[axis] = sign * 0.005f;
            both.run(300);
            equal("reversed and pushed latches", both.output.fault_bits, fault_bit(Fault::OPPOSED));
        }
    }
    // An abrupt end of the push during the test must not look like a reversed motor.
    unsigned latched = 0;
    for (int length = 10; length < 60; length++) {
        Plant_Rig bump;
        bump.activate();
        bump.push_nm[YAW] = 0.03f;
        bump.run(length);
        bump.push_nm[YAW] = 0.0f;
        bump.run(1500);
        latched += bump.output.fault_bits != 0 || fabsf(bump.sample.angle_rad[YAW]) > 0.01f;
    }
    equal("bumps of 10 to 59 ms that latch or do not recover", latched, 0U);
}

void test_reversed_on_a_stop()
{
    for (const float gain : {1.0f, -1.0f}) {
        Plant_Rig rig;
        rig.sample.angle_rad[PITCH] = 1.0f;
        rig.activate();
        rig.gain[PITCH] = gain;
        rig.held[PITCH] = gain > 0.0f;  // a hand pins the healthy joint to the same stop
        Command command = rig.command(Mode::ANGLE, 1000000);
        command.angle_rad[PITCH] = 0.8f;
        rig.run(600, &command);
        equal("only the reversed motor latches", rig.output.fault_bits, gain < 0.0f ? fault_bit(Fault::OPPOSED) : 0U);
    }
}

void test_held_and_released()
{
    for (const float offset_rad : {0.04f, -0.15f, 0.6f}) {
        Plant_Rig rig;
        rig.activate();
        rig.sample.rate_rads[YAW] = 0.0f;
        rig.held[YAW] = true;
        for (int i = 0; i < 300; i++) {  // moved by hand at a steady speed
            rig.sample.angle_rad[YAW] += offset_rad / 300.0f;
            rig.sample.rate_rads[YAW] = offset_rad / 0.3f;
            rig.tick();
        }
        rig.run(10000);
        equal<int>("held: all axes still enabled", rig.output.enabled_axes, ALL_AXES);
        equal<int>("held: reported", rig.output.degraded_axes, axis_bit(YAW));
        yes("held: reason", rig.output.degraded_reason[YAW] == Degraded::HELD);
        yes("held: demand at most 40%", fabsf(rig.output.axis[YAW].torque_nm) <= 0.00801f);
        rig.held[YAW] = false;
        float fastest = 0.0f, past = 0.0f;
        for (int i = 0; i < 2500; i++) {
            rig.run(1);
            fastest = fmaxf(fastest, fabsf(rig.sample.rate_rads[YAW]));
            past = fmaxf(past, -copysignf(1.0f, offset_rad) * rig.sample.angle_rad[YAW]);
        }
        near("released: back where it was", rig.sample.angle_rad[YAW], 0.0, 0.005);
        yes("released: no faster than a commanded move", fastest < 1.25f);
        yes("released: little overshoot", past < 0.026f);
        equal<int>("released: full demand again", rig.output.degraded_axes, 0);
        equal("released: no fault and no new arm", rig.output.fault_bits, 0U);
    }
}

void test_motor_heat()
{
    Plant_Rig held;
    held.activate();
    held.held[PITCH] = true;
    held.sample.angle_rad[PITCH] = 0.1f;
    held.run(59000);
    equal<int>("59 s hold stays enabled", held.output.enabled_axes, ALL_AXES);
    held.run(2000);
    equal("60 s hold inhibits", held.output.fault_bits, fault_bit(Fault::STALLED));
    yes("60 s hold inhibits every axis", inhibited(held.output));

    // 39% demand is under the 40% degraded limit, so only the long limit applies. The
    // position error that gives 7.8 mN m is 49 mrad, which is also a hold.
    Plant_Rig wind;
    wind.activate();
    wind.push_nm[YAW] = 0.0078f;
    wind.run(170000);
    equal("170 s at 39% stays enabled", wind.output.fault_bits, 0U);
    wind.run(6000);
    equal("about 174 s at 39% inhibits", wind.output.fault_bits, fault_bit(Fault::OVERLOAD));

    Plant_Rig breeze;
    breeze.activate();
    breeze.push_nm[YAW] = 0.0072f;
    breeze.run(200000);
    equal("36% can go on", breeze.output.fault_bits, 0U);
}

void test_hold_limits()
{
    // 45% push against a 40% limit: the joint gives way, but full braking keeps it slow.
    Plant_Rig losing;
    losing.activate();
    losing.push_nm[YAW] = 0.009f;
    float fastest = 0.0f;
    for (int i = 0; i < 4000; i++) {
        losing.run(1);
        fastest = fmaxf(fastest, fabsf(losing.sample.rate_rads[YAW]));
    }
    equal("giving way is not a fault", losing.output.fault_bits, 0U);
    // Full braking starts at 1 rad/s. A probe can add 0.029 N m / 0.0002 kg m2 for about 8 ms.
    yes("giving way stays slow", fastest > 0.1f && fastest < 1.0f + 1.16f + 0.15f);

    Rig rig(guarded_profile(), bench_gains());
    rig.activate();
    Command command = rig.command(Mode::ANGLE, 1000000);
    command.angle_rad[PITCH] = 0.021f;  // just above the hold error, reached within 3 ticks
    rig.tick(&command);
    int ticks = 0;
    while (!rig.output.degraded_axes && ticks < 300) {
        rig.tick();
        ticks++;
    }
    near("hold recognised", ticks, 52, 2);
    equal<int>("only that axis is reduced", rig.output.degraded_axes, axis_bit(PITCH));

    Rig small(guarded_profile(), bench_gains());
    small.activate();
    command = small.command(Mode::ANGLE, 1000000);
    command.angle_rad[PITCH] = 0.019f;
    int degraded = 0;
    for (int i = 0; i < 500; i++) {
        small.tick(i ? nullptr : &command);
        degraded += small.output.degraded_axes != 0;
    }
    equal("a smaller error is not a hold", degraded, 0);

    Rig behind(guarded_profile(), bench_gains());
    behind.activate();
    command = behind.command(Mode::ANGLE, 1000000);
    command.angle_rad[YAW] = 0.9f;  // 10 rad/s, so the error passes 0.4 rad on tick 42
    behind.tick(&command);
    ticks = 1;
    while (!behind.output.degraded_axes && ticks < 400) {
        behind.sample.rate_rads[YAW] = 0.15f;  // creeps, so it is not held still
        behind.sample.angle_rad[YAW] += 0.00015f;
        behind.tick();
        ticks++;
    }
    near("large error recognised", ticks, 142, 3);
    yes("large error reason", behind.output.degraded_reason[YAW] == Degraded::TRACKING);
}

void test_sensor_mismatch()
{
    Rig rig(guarded_profile(), bench_gains());
    rig.activate();
    int tick = 0;
    for (int i = 1; i <= 200 && !tick; i++) {
        rig.sample.rate_rads[ROLL] = -0.5f;  // angle grows 0.5 rad/s, speed says the opposite
        rig.sample.angle_rad[ROLL] += 0.0005f;
        rig.tick();
        tick = rig.output.state == State::FAULT ? i : 0;
    }
    near("1 rad/s of disagreement passes 30 mrad", tick, 31, 2);
    equal("mismatch cause", rig.output.fault_bits, fault_bit(Fault::SENSOR_MISMATCH));

    Rig agree(guarded_profile(), bench_gains());
    agree.activate();
    Command command = agree.command(Mode::RATE, 1000000);
    command.rate_rads[ROLL] = 0.5f;
    agree.tick(&command);
    equal("agreeing sensors pass", ticks_to_fault(agree, ROLL, 0.5f, 900), 0);
}

void test_startup()
{
    Profile profile = guarded_profile();
    for (Axis_Profile &axis : profile.axis) {
        axis.protection.startup_demand = 0.2f;
        axis.protection.startup_travel_rad = 0.01f;
        axis.protection.startup_hold_rad = 0.005f;
        axis.protection.startup_hold_us = 20000;
    }
    Rig rig(profile, bench_gains(10.0f));
    rig.activate();
    equal<int>("unproven after arming", rig.output.unproven_axes, ALL_AXES);
    Command command = rig.command(Mode::ANGLE, 1000000);
    command.angle_rad[PITCH] = 0.5f;
    for (int i = 0; i < 5; i++) {
        rig.tick(i ? nullptr : &command);
    }
    near("demand limited to 20%", rig.output.axis[PITCH].torque_nm, 0.1, 1e-7);
    for (int i = 0; i < 12; i++) {  // 12 mrad along the demand
        rig.sample.rate_rads[PITCH] = 1.0f;
        rig.sample.angle_rad[PITCH] += 0.001f;
        rig.tick();
    }
    equal<int>("right motion proves pitch only", rig.output.unproven_axes, axis_bit(ROLL) | axis_bit(YAW));
    near("full demand returns", rig.output.axis[PITCH].torque_nm, 0.5, 0);

    Rig held(profile, bench_gains(10.0f));
    held.activate();
    for (int i = 0; i < 19; i++) {
        held.tick();
    }
    equal<int>("not proven before the hold time", held.output.unproven_axes, ALL_AXES);
    held.tick();
    held.tick();
    equal<int>("holding proves every axis", held.output.unproven_axes, 0);
    held.controller.disarm();
    held.tick();
    held.controller.arm(Source::CAMERA);
    held.tick();
    equal<int>("each arm is checked again", held.output.unproven_axes, ALL_AXES);

    Rig wrong(profile, bench_gains(10.0f));
    wrong.activate();
    for (int i = 0; i < 200; i++) {
        wrong.sample.rate_rads[YAW] = -1.0f;
        wrong.sample.angle_rad[YAW] -= 0.001f;
        wrong.tick();
    }
    yes("motion against the demand never proves the axis", (wrong.output.unproven_axes & axis_bit(YAW)) != 0);
}

// A joint with 100 rad/s2 of authority cannot follow a 1000 rad/s2 trajectory. It saturates
// both ways and must still not trip.
void test_saturated_steps()
{
    for (const float inertia_scale : {0.9f, 1.0f, 1.25f}) {
        Profile profile = bench_profile();
        for (Axis_Profile &axis : profile.axis) {
            axis.accel_max_radss = 1000.0f;
            axis.rate_max_rads = 2.0f;
            axis.torque_max_nm = 0.02f;
            axis.protection = {0.25f, 0.052f, 0.5f, 0.026f, 0.0087f, 500000, 0.26f, 200000, 0.052f, 100000,
                               0.0f, 0.0f, 0.0f, 0, 0.35f, 5000, 150000, 0.4f, 0.052f, 200000, 60000000, 0.38f,
                               174000000};
        }
        Rig rig(profile, bench_gains(3.2f, 0.005f, 0.04f));
        rig.activate();
        const float inertia = 0.0002f * inertia_scale;
        for (int i = 0; i < 4000; i++) {
            Command command = rig.command(Mode::ANGLE, 1000000);
            command.angle_rad[PITCH] = (i / 1000) % 2 ? -0.9f : 0.9f;
            rig.tick(i % 1000 ? nullptr : &command);
            float &rate = rig.sample.rate_rads[PITCH];
            rate += (rig.output.axis[PITCH].torque_nm - 0.0004f * rate) / inertia * 0.001f;
            rig.sample.angle_rad[PITCH] += rate * 0.001f;
        }
        equal("no trip", rig.output.fault_bits, 0U);
        yes("every step saturated", rig.controller.counters().saturated_ticks >= 4);
        near("the last step settled", rig.sample.angle_rad[PITCH], -0.9, 0.01);
    }
}

const Case CASES[] = {
    {"CORE-UNITS", "units", test_units},
    {"CORE-UNITS", "rate_integration", test_rate_integration},
    {"CORE-ARM", "arming", test_arming},
    {"CORE-SAMPLE", "bad_samples", test_bad_samples},
    {"CORE-SAMPLE", "sample_boundaries", test_sample_boundaries},
    {"CORE-TIME", "time", test_time},
    {"CORE-FAULT", "fault_priority", test_fault_priority},
    {"CORE-LEASE", "rate_expiry", test_rate_expiry},
    {"CORE-LEASE", "lease_expiry", test_lease_expiry},
    {"CORE-LEASE", "ownership", test_ownership},
    {"CORE-COMMAND", "bad_commands", test_bad_commands},
    {"CORE-PID", "saturation", test_saturation},
    {"CORE-PID", "reference_pid", test_reference_pid},
    {"CORE-TRAJECTORY", "trajectory_limits", test_trajectory_limits},
    {"CORE-TRAJECTORY", "mode_change", test_mode_change},
    {"CORE-TRAJECTORY", "continuous_yaw", test_continuous_yaw},
    {"CORE-PROTECTION", "reversed_or_pushed", test_reversed_or_pushed},
    {"CORE-PROTECTION", "reversed_on_a_stop", test_reversed_on_a_stop},
    {"CORE-PROTECTION", "held_and_released", test_held_and_released},
    {"CORE-PROTECTION", "hold_limits", test_hold_limits},
    {"CORE-PROTECTION", "motor_heat", test_motor_heat},
    {"CORE-PROTECTION", "sensor_mismatch", test_sensor_mismatch},
    {"CORE-PROTECTION", "startup", test_startup},
    {"CORE-PROTECTION", "saturated_steps", test_saturated_steps},
    {"CORE-UPDATE", "update", test_update},
    {"CORE-REPLAY", "replay_and_instances", test_replay_and_instances},
    {"CORE-DRIVE", "actuator_group", test_actuator_group},
};

}  // namespace

int main()
{
    return run(CASES);
}
