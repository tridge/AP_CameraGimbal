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
    no("arm refused while active", rig.controller.arm(Source::CAMERA));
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
    yes("arm before a disarm tick", rig.controller.arm(Source::WEB));
    rig.tick();
    rig.controller.disarm();
    no("arm refused until drives saw the disarm", rig.controller.arm(Source::WEB));
    rig.tick();
    yes("disarm reaches the drives", inhibited(rig.output));
    yes("then arm is accepted", rig.controller.arm(Source::WEB));

    // An arm request that meets a fault is dropped, not kept for after the clear.
    rig.sample.angle_rad[YAW] = NAN;
    rig.tick();
    rig.sample.angle_rad[YAW] = 0.0f;
    rig.controller.clear_fault();
    for (int i = 0; i < 5; i++) {
        rig.tick();
    }
    yes("a request never outlives a fault", inhibited(rig.output) && rig.output.state == State::READY);

    Rig raw(bench_profile(), bench_gains());
    raw.sample.calibrated_axes = ALL_AXES & ~axis_bit(PITCH);
    for (int i = 0; i < 10; i++) {
        raw.tick();
    }
    equal("uncalibrated stays in CHECKS", raw.output.state, State::CHECKS);
    equal<int>("and names the axis", raw.output.uncalibrated_axes, axis_bit(PITCH));
    equal("without a fault", raw.output.fault_bits, 0U);
    no("uncalibrated cannot arm", raw.controller.arm(Source::CAMERA));
    raw.sample.calibrated_axes = ALL_AXES;
    raw.tick();
    equal("calibration completes the checks", raw.output.state, State::READY);
    raw.sample.calibrated_axes = 0;
    raw.controller.arm(Source::CAMERA);
    raw.tick();
    yes("calibration lost with an arm pending", inhibited(raw.output) && raw.output.state == State::FAULT);

    // Too large a gain makes the control law fail. No axis may keep its demand.
    Gain_Set gains = bench_gains();
    gains.axis[YAW].kp = 3.0e38f;
    Rig broken(bench_profile(), gains);
    broken.activate();
    broken.sample.angle_rad[PITCH] = broken.sample.angle_rad[YAW] = -0.5f;
    Command far = broken.command(Mode::ANGLE, 1000000);
    far.angle_rad[YAW] = 1.0f;
    for (int i = 0; i < 300; i++) {
        broken.tick(i ? nullptr : &far);
    }
    yes("control failure inhibits every axis", inhibited(broken.output));
    equal("control failure latches", broken.output.fault_bits, fault_bit(Fault::CONTROL));
    equal("control failure state", broken.output.state, State::FAULT);
}

// Driver failures, including drives the profile does not use.
void test_drive_faults()
{
    Rig rig(bench_profile(), bench_gains());
    rig.sample.drive_fault_axes = axis_bit(PITCH);
    rig.tick();
    equal("a failure in the first tick latches", rig.output.fault_bits, fault_bit(Fault::DRIVE));
    rig.sample.drive_fault_axes = 0;
    rig.controller.clear_fault();
    rig.ready();
    rig.controller.arm(Source::CAMERA);
    rig.tick();
    rig.sample.drive_fault_axes = axis_bit(YAW);
    rig.sample.drive_fault_time_us = rig.now_us + 400;
    const uint64_t failed_us = rig.sample.drive_fault_time_us;
    rig.tick();
    equal("the driver's own time is kept", rig.output.drive_fault_time_us, failed_us);
    rig.sample.drive_fault_time_us = failed_us + 1000;
    rig.tick();
    equal("the first failure is kept", rig.output.drive_fault_time_us, failed_us);
    rig.sample.drive_fault_axes = 0;
    rig.controller.clear_fault();
    rig.tick();
    equal<uint64_t>("clear forgets the time", rig.output.drive_fault_time_us, 0);
    for (const uint64_t time_us : {uint64_t{0}, UINT64_MAX}) {
        Rig vague(bench_profile(), bench_gains());
        vague.activate();
        vague.sample.drive_fault_axes = axis_bit(ROLL);
        vague.sample.drive_fault_time_us = time_us;
        vague.tick();
        equal("an unknown or impossible time becomes the tick", vague.output.drive_fault_time_us, vague.now_us);
    }

    Profile profile = bench_profile();
    Gain_Set gains = bench_gains();
    profile.axis[ROLL] = {};
    gains.axis[ROLL] = {};
    Rig spare(profile, gains);
    spare.activate();
    spare.sample.drive_fault_axes = axis_bit(ROLL);
    spare.tick();
    yes("an unused drive inhibits all", inhibited(spare.output));
    equal("an unused drive latches", spare.output.fault_bits, fault_bit(Fault::DRIVE));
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
    {"infinite angle", Fault::NON_FINITE, [](Rig &rig, uint8_t axis) { rig.sample.angle_rad[axis] = INFINITY; }},
    {"out of travel upward", Fault::OUT_OF_TRAVEL, [](Rig &rig, uint8_t axis) { rig.sample.angle_rad[axis] = 1.2f; }},
    {"overspeed", Fault::OVERSPEED, [](Rig &rig, uint8_t axis) { rig.sample.rate_rads[axis] = 101.0f; }},
    {"overspeed backward", Fault::OVERSPEED, [](Rig &rig, uint8_t axis) { rig.sample.rate_rads[axis] = -101.0f; }},
    {"calibration lost", Fault::UNCALIBRATED, [](Rig &rig, uint8_t axis) {
         rig.sample.calibrated_axes = static_cast<uint8_t>(rig.sample.calibrated_axes & ~axis_bit(axis)); }},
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
            const bool repeated = bad.fault == Fault::SAMPLE_STALE;  // that case also steps back in time
            equal("exact cause recorded", rig.output.fault_bits,
                  fault_bit(bad.fault) | (repeated ? fault_bit(Fault::SAMPLE_REVERSED) : 0U));
            equal("fault time", rig.output.fault_time_us, rig.now_us);

            rig.sample = good;
            rig.tick();
            rig.tick();
            yes("fault latches after recovery", inhibited(rig.output) && rig.output.state == State::FAULT);
            no("arm refused in FAULT", rig.controller.arm(Source::CAMERA));
            rig.controller.disarm();
            equal("disarm does not clear a fault", rig.controller.state(), State::FAULT);
            yes("explicit clear", rig.controller.clear_fault());
            equal("clear repeats the checks", rig.controller.state(), State::CHECKS);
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

    // 0.1 rad beyond travel is tolerated, and a speed equal to the limit.
    Rig margin(bench_profile(), bench_gains());
    margin.activate();
    for (const float sign : {1.0f, -1.0f}) {
        margin.sample.angle_rad[YAW] = sign * 1.09f;
        margin.sample.rate_rads[PITCH] = sign * 100.0f;
        margin.tick();
        equal("within the travel margin", margin.output.fault_bits, 0U);
    }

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

    Rig asleep(bench_profile(), bench_gains());
    asleep.activate();
    asleep.now_us += uint64_t{1} << 32;  // a pause that looks short in 32 bits
    asleep.tick();
    equal("72 minute pause", asleep.output.fault_bits, fault_bit(Fault::DEADLINE_MISSED));

    uint32_t counter = UINT32_MAX - 1;
    count_up(counter);
    count_up(counter);
    equal("counters stop at their maximum", counter, UINT32_MAX);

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
    yes("earlier cause kept", (rig.output.fault_bits & fault_bit(Fault::DEADLINE_MISSED)) != 0);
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

    // The lease counts from receipt, not from the tick that took the command.
    Rig late_lease(profile, bench_gains());
    late_lease.activate();
    late_lease.tick();
    late_lease.tick();
    Command old = late_lease.command(Mode::KEEP_ALIVE, 5000);
    old.receipt_us -= 2000;
    late_lease.tick(&old);
    int ticks = 0;
    while (late_lease.output.enabled_axes && ticks < 50) {
        late_lease.tick();
        ticks++;
    }
    equal("lease ends 10 ms after receipt", ticks, 8);

    // A stop leaves no motion deadline or lifetime behind for the next arm.
    Rig again(profile, bench_gains());
    again.activate();
    Command move = again.command(Mode::RATE, 10000);
    move.rate_rads[YAW] = 1.0f;
    again.tick(&move);
    again.controller.disarm();
    again.tick();
    again.controller.arm(Source::CAMERA);
    again.tick();
    again.tick();
    near("nothing moves after a new arm", again.output.setpoint_rads[YAW], 0, 0);
    again.tick(&move);
    equal("a command from before the arm is refused", again.output.command_result, Command_Result::REPLAYED);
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
    web = rig.command(Mode::KEEP_ALIVE);
    web.source = Source::CAMERA;
    web.takeover = true;
    rig.tick(&web);
    equal("keep-alive never takes over", rig.output.command_result, Command_Result::LEASE_HELD);
    camera.takeover = true;
    rig.tick(&camera);
    equal("replayed takeover refused", rig.output.command_result, Command_Result::REPLAYED);
    equal("rejections counted", rig.controller.counters().rejected_commands, 4U);

    // A stop wins over everything else received in the same microsecond, however late.
    Rig stop(bench_profile(), bench_gains());
    stop.activate();
    Command rate = stop.command(Mode::RATE);
    rate.rate_rads[PITCH] = 1.0f;
    stop.tick(&rate);
    Command hold = rate;
    hold.mode = Mode::HOLD;
    stop.tick(&hold);
    equal("stop with an equal receipt time", stop.output.command_result, Command_Result::ACCEPTED);
    for (const Mode mode : {Mode::RATE, Mode::ANGLE, Mode::RECENTER}) {
        Command again = rate;
        again.mode = mode;
        stop.tick(&again);
        equal("motion cannot undo it", stop.output.command_result, Command_Result::REPLAYED);
    }
    near("and nothing moves", stop.output.setpoint_rads[PITCH], 0, 0);
    stop.tick(&hold);
    equal("a repeated stop is fine", stop.output.command_result, Command_Result::ACCEPTED);
    Command alive = rate;
    alive.mode = Mode::KEEP_ALIVE;
    stop.tick(&alive);
    equal("so is a keep-alive", stop.output.command_result, Command_Result::ACCEPTED);
    Command later = stop.command(Mode::KEEP_ALIVE);
    stop.tick(&later);
    later.mode = Mode::RATE;
    stop.tick(&later);
    equal("newer motion is accepted", stop.output.command_result, Command_Result::ACCEPTED);

    // An arm starts afresh: motion received in its own microsecond is new.
    hold = stop.command(Mode::HOLD);
    stop.tick(&hold);
    stop.controller.disarm();
    stop.tick();
    stop.controller.arm(Source::CAMERA);
    Command first = stop.command(Mode::RATE);
    stop.tick(&first);
    equal("motion in the arming tick", stop.output.command_result, Command_Result::ACCEPTED);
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
        {"earth without attitude", Command_Result::BAD_FRAME, [](Command &c) { c.earth_axes = axis_bit(YAW); }},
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

void test_command_boundaries()
{
    Rig rig(bench_profile(), bench_gains());
    rig.activate();
    Command longest = rig.command(Mode::HOLD, 1000000);
    rig.tick(&longest);
    equal("longest lifetime", rig.output.command_result, Command_Result::ACCEPTED);
    Command last = rig.command(Mode::HOLD, 1000);
    last.receipt_us -= 1000;
    last.expiry_us -= 1000;  // the next tick
    rig.tick(&last);
    equal("expiry equal to now", rig.output.command_result, Command_Result::EXPIRED);

    Profile profile = bench_profile();
    Gain_Set gains = bench_gains();
    profile.axis[ROLL] = {};
    gains.axis[ROLL] = {};
    Rig two(profile, gains);
    two.activate();
    Command all = two.command(Mode::RATE);
    two.tick(&all);
    equal("an absent axis is refused", two.output.command_result, Command_Result::BAD_AXES);

    // Selecting one axis stops the others.
    Rig one(bench_profile(), bench_gains());
    one.activate();
    Command both = one.command(Mode::RATE);
    both.rate_rads[PITCH] = both.rate_rads[YAW] = 1.0f;
    one.tick(&both);
    Command pitch = one.command(Mode::RATE, 100000, axis_bit(PITCH));
    pitch.rate_rads[PITCH] = 1.0f;
    one.tick(&pitch);
    near("selected axis moves", one.output.setpoint_rads[PITCH], 1.0, 1e-6);
    near("unselected axis stops", one.output.setpoint_rads[YAW], 0, 0);

    // The integration step is the measured interval: 1 rad/s for 1400 us.
    const float from = one.output.setpoint_rad[PITCH];
    one.tick(nullptr, 1400);
    near("uses the measured interval", one.output.setpoint_rad[PITCH] - from, 0.0014, 1e-7);

    profile = bench_profile();
    profile.axis[YAW].centre_rad = 0.3f;
    Rig centred(profile, bench_gains());
    centred.activate();
    Command centre = centred.command(Mode::RECENTER, 1000000);
    for (int i = 0; i < 200; i++) {
        centred.tick(i ? nullptr : &centre);
    }
    near("recenter goes to the profile's centre", centred.output.setpoint_rad[YAW], 0.3, 1e-6);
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

    // 0.45 N m proportional against a 0.5 N m limit leaves the integrator 0.05 N m.
    for (const float sign : {1.0f, -1.0f}) {
        Rig windup(bench_profile(), bench_gains(1.0f, 10.0f));
        windup.activate();
        windup.sample.angle_rad[ROLL] = -sign * 0.45f;
        for (int i = 0; i < 1000; i++) {
            windup.tick();
        }
        windup.sample.angle_rad[ROLL] = 0.0f;
        windup.tick();
        near("no wind-up beyond the limit", windup.output.axis[ROLL].torque_nm, sign * 0.05f, 1e-6);
    }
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

    // Running into travel brakes at 10 rad/s2 as well, on both sides.
    for (const float sign : {1.0f, -1.0f}) {
        Rig run(profile, bench_gains());
        run.activate();
        Command rate = run.command(Mode::RATE, 1000000);
        rate.rate_rads[PITCH] = sign;
        float last = 0.0f, hardest = 0.0f;
        for (int i = 0; i < 1500; i++) {
            rate.receipt_us = run.now_us + 1000;
            rate.expiry_us = rate.receipt_us + 1000000;
            run.tick(&rate);
            hardest = fmaxf(hardest, fabsf(run.output.setpoint_rads[PITCH] - last));
            last = run.output.setpoint_rads[PITCH];
        }
        // Rounding may merge the last two 10 mrad/s steps. Unbraked arrival would drop 1 rad/s.
        yes("brakes before travel ends", hardest < 0.0202f);
        near("reaches the end of travel", run.output.setpoint_rad[PITCH], sign, 1e-4);
    }

    // Arming within the margin but outside travel starts at the limit.
    Rig outside(profile, bench_gains());
    outside.sample.angle_rad[YAW] = 1.05f;
    outside.activate();
    near("setpoint starts inside travel", outside.output.setpoint_rad[YAW], 1.0, 0);
    near("at rest", outside.output.setpoint_rads[YAW], 0, 0);

    // 0.1 deg/s near 2 rad moves 15 float steps per tick. 10 s must still give 1 degree.
    profile.axis[YAW].min_rad = -3.0f;
    profile.axis[YAW].max_rad = 3.0f;
    Rig slow(profile, bench_gains());
    slow.sample.angle_rad[YAW] = -2.05f;
    slow.activate();
    for (int i = 0; i < 10000; i++) {
        Command rate = slow.command(Mode::RATE, 1000000);
        rate.rate_rads[YAW] = 0.00174532925f;
        slow.tick(i % 100 ? nullptr : &rate);
    }
    near("slow rate is exact", slow.output.setpoint_rad[YAW], -2.05 + 0.0174532925, 2e-5);
}

// Yielding to a hand and returning, with the joint placed directly.
void test_yield()
{
    Profile profile = bench_profile();
    for (Axis_Profile &axis : profile.axis) {
        axis.rate_max_rads = 1.0f;
        axis.accel_max_radss = 20.0f;
        // Held beyond 20 mrad for 50 ms, 50 mrad of leash, recovers after 20 ms.
        axis.protection = UNUSED_PROTECTION;
        axis.protection.stall_error_rad = 0.02f;
        axis.protection.stall_travel_rad = 0.005f;
        axis.protection.stall_us = 50000;
        axis.protection.yield_error_rad = 0.05f;
        axis.protection.recover_us = 20000;
        axis.protection.degraded_demand = 0.4f;
    }
    // command: 0 none, 1 RATE zero repeated, 2 HOLD repeated, 3 a new RATE zero once held.
    for (int script = 0; script < 4; script++) {
        Rig rig(profile, bench_gains());
        rig.activate();
        float fastest = 0.0f;
        const auto run = [&](int ticks, float angle_rad, bool follow) {
            for (int i = 0; i < ticks; i++) {
                rig.sample.angle_rad[YAW] = follow ? rig.output.setpoint_rad[YAW] : angle_rad;
                const float before = rig.output.setpoint_rad[YAW];
                Command command = rig.command(script == 2 ? Mode::HOLD : Mode::RATE);
                const bool send = (script == 1 || script == 2) ? i % 50 == 0 : script == 3 && !follow && i == 700;
                rig.tick(send ? &command : nullptr);
                fastest = fmaxf(fastest, fabsf(rig.output.setpoint_rad[YAW] - before));
            }
        };
        run(1, 0.0f, false);
        run(800, 0.5f, false);
        near("setpoint waits 50 mrad from the joint", rig.output.setpoint_rad[YAW], 0.45, 1e-4);
        near("at rest while waiting", rig.output.setpoint_rads[YAW], 0.0, 0.0);
        run(1500, 0.0f, true);
        near(script == 3 ? "a new motion starts from here" : "returns to the held pose",
             rig.output.setpoint_rad[YAW], script == 3 ? 0.45 : 0.0, 2e-3);
        yes("never faster than 1 rad/s", fastest <= 0.001001f);
        equal("no fault", rig.output.fault_bits, 0U);
    }

    // Beyond travel but inside the margin the setpoint stays inside travel.
    Rig edge(profile, bench_gains());
    edge.sample.angle_rad[PITCH] = 0.9f;
    edge.activate();
    edge.sample.angle_rad[PITCH] = 1.09f;
    float highest = 0.0f;
    for (int i = 0; i < 1000; i++) {
        edge.tick();
        highest = fmaxf(highest, edge.output.setpoint_rad[PITCH]);
    }
    near("yields up to the end of travel", highest, 1.0, 1e-6);

    // Motion that expires while the joint is held still returns afterwards.
    Rig expired(profile, bench_gains());
    expired.activate();
    Command rate = expired.command(Mode::RATE, 300000);
    expired.tick(&rate);
    expired.sample.angle_rad[YAW] = 0.3f;
    for (int i = 0; i < 1500; i++) {
        if (i >= 500) {
            expired.sample.angle_rad[YAW] = expired.output.setpoint_rad[YAW];
        }
        expired.tick();
    }
    near("an expired rate keeps the pose to return to", expired.output.setpoint_rad[YAW], 0.0, 2e-3);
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
    Command brief = rig.command(Mode::RATE, 1500);
    brief.rate_rads[YAW] = -2.0f;
    rig.tick(&brief);
    rig.tick();
    yes("still moving before expiry", fabsf(rig.output.setpoint_rads[YAW]) > 0.1f);
    const float stopped_rad = rig.output.setpoint_rad[YAW];
    rig.tick();
    near("expiry stops at once, without a ramp", rig.output.setpoint_rads[YAW], 0, 0);
    near("and without a step", rig.output.setpoint_rad[YAW], stopped_rad, 0);
    rig.tick(&centre);
    centre = rig.command(Mode::RECENTER, 1000000);
    rig.tick(&centre);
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
    // A joint just across the wrap is close, and the published setpoint stays wrapped.
    Rig seam(profile, bench_gains());
    seam.sample.angle_rad[YAW] = 3.14f;
    seam.activate();
    Command over = seam.command(Mode::ANGLE, 1000000);
    over.angle_rad[YAW] = -3.10f;
    float widest = 0.0f;
    for (int i = 0; i < 300; i++) {
        seam.tick(i ? nullptr : &over);
        widest = fmaxf(widest, fabsf(seam.output.setpoint_rad[YAW]));
    }
    yes("setpoint stays within +/- pi", widest <= 3.1415928f);
    near("arrives across the seam", seam.output.setpoint_rad[YAW], -3.10, 1e-5);
    near("with the short error", seam.output.axis[YAW].torque_nm, 2 * PI_D - 6.24, 1e-4);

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
    equal("back to CHECKS, not READY", rig.controller.state(), State::CHECKS);
    rig.tick();
    equal("leaving repeats the checks", rig.output.state, State::READY);

    rig.sample.angle_rad[YAW] = NAN;
    rig.tick();
    yes("update allowed from fault", rig.controller.enter_update());
    rig.tick();
    equal("diagnostics preserved", rig.output.fault_bits, fault_bit(Fault::NON_FINITE));
    rig.controller.leave_update();
    equal("failed entry returns to FAULT", rig.controller.state(), State::FAULT);
    rig.tick();
    equal("and names the fault as the reason", rig.output.stop_reason, Stop_Reason::FAULT);

    Rig failing(bench_profile(), bench_gains());
    failing.ready();
    yes("update entered", failing.controller.enter_update());
    failing.sample.drive_fault_axes = axis_bit(ROLL);
    failing.tick();
    equal("still updating", failing.output.state, State::UPDATE_PENDING);
    equal("reason is still the update", failing.output.stop_reason, Stop_Reason::UPDATE);
    equal("a failure during the update is recorded", failing.output.fault_bits, fault_bit(Fault::DRIVE));
    failing.sample.drive_fault_axes = 0;
    failing.controller.leave_update();
    failing.tick();
    equal("and needs a clear", failing.output.state, State::FAULT);

    // The sensor clock may restart during an update or before a clear.
    Rig clock(bench_profile(), bench_gains(), 1000000);
    clock.ready();
    clock.controller.enter_update();
    clock.controller.leave_update();
    clock.now_us += 1000;
    clock.sample.time_us = clock.now_us - 2500;
    clock.step();
    equal("older sample time after an update", clock.output.state, State::READY);
    clock.sample.angle_rad[YAW] = NAN;
    clock.tick();
    clock.sample.angle_rad[YAW] = 0.0f;
    clock.controller.clear_fault();
    clock.now_us += 1000;
    clock.sample.time_us = clock.now_us - 2500;
    clock.step();
    equal("older sample time after a clear", clock.output.state, State::READY);

    Gain_Set bad = bench_gains();
    bad.schema++;
    Controller rejected;
    rejected.init(bench_profile(), bad);
    Output output;
    rejected.step(1000, Sample{}, nullptr, output);
    no("no update without an accepted profile", rejected.enter_update());
    no("no clear either", rejected.clear_fault());
    rejected.step(2000, Sample{}, nullptr, output);
    equal("stays in FAULT", output.state, State::FAULT);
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
    bool broken{};       // apply and fault fail
    bool failing{};      // only the fault query fails
    bool stuck{};        // inhibit reports a failure, although the drive is off
    bool stale_start{};  // was enabled before any demand arrived
    bool loaded{};
    unsigned applied{};
    unsigned inhibits{};
    float torque_nm{};
    uint64_t failed_us{};
};

Fake_Drive &drive(void *context) { return *static_cast<Fake_Drive *>(context); }

const Actuator_Ops FAKE_OPS = {
    [](void *) { return Actuator_Limits{Drive_Kind::TORQUE, -0.5f, 0.5f}; },
    [](void *context) {
        Fake_Drive &self = drive(context);
        self.enabled = self.loaded = false;
        self.inhibits++;
        return self.stuck ? Status::FAILED : Status::OK;
    },
    [](void *context) {
        Fake_Drive &self = drive(context);
        self.stale_start = self.stale_start || !self.loaded;
        self.enabled = true;
        return Status::OK;
    },
    [](void *context, const Axis_Output &demand) {
        Fake_Drive &self = drive(context);
        self.applied++;
        self.loaded = true;
        self.torque_nm = demand.torque_nm;
        return self.broken ? Status::FAILED : Status::OK;
    },
    [](void *context, uint64_t &time_us) {
        const Fake_Drive &self = drive(context);
        time_us = self.failed_us;
        return self.broken || self.failing ? Status::FAILED : Status::OK;
    },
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

    // Every drive that can be inhibited is, whatever its neighbours lack.
    Fake_Drive mixed[AXIS_COUNT];
    for (Fake_Drive &item : mixed) {
        item.enabled = true;
    }
    incomplete = FAKE_OPS;
    incomplete.fault = nullptr;
    no("missing fault query refused", group.init({{&mixed[0], &incomplete}, {&mixed[1], &FAKE_OPS}, {&mixed[2], &FAKE_OPS}}));
    no("all of them are off", mixed[0].enabled || mixed[1].enabled || mixed[2].enabled);
    mixed[0].stuck = true;
    mixed[1].enabled = mixed[2].enabled = true;
    no("a failed inhibit refuses the group", group.init({{&mixed[0], &FAKE_OPS}, {&mixed[1], &FAKE_OPS}, {&mixed[2], &FAKE_OPS}}));
    no("after trying the others", mixed[1].enabled || mixed[2].enabled);

    Fake_Drive set[AXIS_COUNT];
    yes("fresh group", group.init({{&set[0], &FAKE_OPS}, {&set[1], &FAKE_OPS}, {&set[2], &FAKE_OPS}}));
    group.apply(output);
    no("no drive starts before its demand", set[0].stale_start || set[1].stale_start || set[2].stale_start);
    set[PITCH].failing = true;
    set[PITCH].failed_us = 700;
    set[YAW].failing = true;
    set[YAW].failed_us = 500;
    set[ROLL].failed_us = 100;  // healthy, so its time means nothing
    equal<int>("a reported failure alone counts", group.apply(output), axis_bit(PITCH) | axis_bit(YAW));
    no("and inhibits every drive", set[0].enabled || set[1].enabled || set[2].enabled);
    equal<uint64_t>("earliest failure time", group.fault_time_us(), 500);
    set[PITCH].failing = set[YAW].failing = false;
    equal<int>("healthy again", group.apply(output), 0);
    equal<uint64_t>("no failure, no time", group.fault_time_us(), 0);
    yes("drives are enabled again after an inhibit", set[0].enabled && set[1].enabled && set[2].enabled);

    for (Fake_Drive &item : set) {
        item.stuck = true;
        item.inhibits = 0;
    }
    equal<int>("every failed inhibit is reported", group.inhibit_all(), ALL_AXES);
    yes("every drive was tried", set[0].inhibits == 1 && set[1].inhibits == 1 && set[2].inhibits == 1);
    for (Fake_Drive &item : set) {
        item.stuck = false;
    }
    Output low = output;
    low.axis[ROLL].torque_nm = -0.6f;
    equal<int>("demand below the drive limit", group.apply(low), axis_bit(ROLL));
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
    // The test demand pulls a reversed joint off its stop. 8.7 mrad inward is the verdict,
    // well before the 17.5 mrad that would only raise a suspicion.
    for (const float side : {1.0f, -1.0f}) {
        Plant_Rig rig;
        rig.sample.angle_rad[PITCH] = side;
        rig.activate();
        rig.gain[PITCH] = -1.0f;
        Command command = rig.command(Mode::ANGLE, 1000000);
        command.angle_rad[PITCH] = side * 0.8f;
        rig.run(1, &command);
        float inward = 0.0f;
        for (int i = 0; i < 600 && rig.output.state == State::ACTIVE; i++) {
            inward = 1.0f - side * rig.sample.angle_rad[PITCH];
            rig.run(1);
        }
        equal("reversed on its stop", rig.output.fault_bits, fault_bit(Fault::OPPOSED));
        near("verdict travel", inward, 0.0095, 0.002);
    }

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
        if (gain > 0.0f) {
            rig.held[PITCH] = false;
            rig.run(1500);
            near("the healthy joint then obeys", rig.sample.angle_rad[PITCH], 0.8, 0.01);
        }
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

void test_rearm_after_hold()
{
    Plant_Rig rig;
    rig.activate();
    rig.held[YAW] = true;
    rig.sample.angle_rad[YAW] = 0.1f;
    rig.run(1000);
    equal<int>("held", rig.output.degraded_axes, axis_bit(YAW));
    rig.controller.disarm();
    rig.held[YAW] = false;
    rig.run(1);
    yes("armed again", rig.controller.arm(Source::CAMERA));
    rig.run(2);
    equal("active", rig.output.state, State::ACTIVE);
    equal<int>("the old hold is forgotten", rig.output.degraded_axes, 0);

    Plant_Rig pushed;
    pushed.activate();
    pushed.push_nm[YAW] = 0.05f;
    for (int i = 0; i < 500 && !pushed.output.probing; i++) {
        pushed.run(1);
    }
    yes("testing the motor", pushed.output.probing);
    pushed.controller.disarm();
    pushed.push_nm[YAW] = 0.0f;
    pushed.run(1);
    pushed.sample.rate_rads[YAW] = 0.0f;
    yes("armed again", pushed.controller.arm(Source::CAMERA));
    pushed.run(2);
    equal("active", pushed.output.state, State::ACTIVE);
    yes("the old test is forgotten", !pushed.output.probing);
}

// An axis that is being tested already goes on with its own test.
void test_join_while_probing()
{
    Axis_Monitor late;  // armed long after power-up, away from its target at once
    late.configure(Plant_Rig::plant_profile().axis[YAW]);
    late.start(9000000, 9000000, 0.0f);
    late.check(9001000, 9001000, 0.0f, 0.0f, 0.1f);
    yes("a hold is timed from the arm", late.degraded() == Degraded::NONE);

    Axis_Monitor monitor;
    monitor.configure(Plant_Rig::plant_profile().axis[YAW]);
    monitor.start(0, 0, 0.0f);
    Axis_Output demand{};
    float angle = 0.0f;
    uint64_t now_us = 0;
    for (int i = 0; i < 200 && !monitor.probing(); i++) {
        now_us += 1000;
        angle -= 0.001f;
        monitor.check(now_us, now_us, angle, -1.0f, -angle);
        demand.kind = Drive_Kind::TORQUE;
        demand.torque_nm = 0.5f * monitor.demand_limit();
        monitor.shape(demand);
    }
    yes("probing", monitor.probing());
    yes("turned around", demand.torque_nm < 0.0f);
    monitor.join_probe(now_us, angle, 1.0f);
    monitor.shape(demand);
    yes("still turned around", demand.torque_nm < 0.0f);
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

    // Cool time counts back: 40 s held, 50 s free, 40 s held is fine. With 5 s free it is not.
    for (const int free_ms : {50000, 5000}) {
        Plant_Rig again;
        again.activate();
        again.held[PITCH] = true;
        again.sample.angle_rad[PITCH] = 0.1f;
        again.run(40000);
        again.held[PITCH] = false;
        again.run(free_ms);
        equal("free and healthy", again.output.fault_bits, 0U);
        again.sample.angle_rad[PITCH] = 0.1f;
        again.sample.rate_rads[PITCH] = 0.0f;
        again.held[PITCH] = true;
        again.run(20000);
        equal("the clock went back a little", again.output.fault_bits, 0U);
        again.run(20000);
        equal("only a real rest cools the motor", again.output.fault_bits,
              free_ms == 5000 ? fault_bit(Fault::STALLED) : 0U);
    }

    // A healthy axis that carries 45% load on target is not a hold.
    Plant_Rig loaded;
    loaded.controller.init(Plant_Rig::plant_profile(), bench_gains(0.5f, 0.0f, 0.02f));
    loaded.activate();
    loaded.push_nm[YAW] = 0.009f;
    loaded.run(70000);
    equal("load without a hold", loaded.output.fault_bits, 0U);
    equal<int>("is not degraded", loaded.output.degraded_axes, 0);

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
    for (int i = 0; i < 100; i++) {
        rig.tick();
    }
    rig.sample.angle_rad[PITCH] = 0.002f;  // 19 mrad left, just inside
    for (int i = 0; i < 15; i++) {
        rig.tick();
    }
    equal<int>("not yet recovered", rig.output.degraded_axes, axis_bit(PITCH));
    for (int i = 0; i < 10; i++) {
        rig.tick();
    }
    equal<int>("recovered after 20 ms", rig.output.degraded_axes, 0);
    rig.sample.angle_rad[PITCH] = 0.0f;
    for (int i = 0; i < 100; i++) {
        rig.tick();
    }
    equal<int>("held again", rig.output.degraded_axes, axis_bit(PITCH));
    rig.controller.disarm();
    rig.tick();
    rig.controller.arm(Source::CAMERA);
    rig.tick();
    rig.tick();
    equal<int>("a new arm starts undegraded", rig.output.degraded_axes, 0);

    // One fast tick right after arming is not a hold, although its error is large.
    Profile quick_profile = guarded_profile();
    quick_profile.axis[YAW].protection.tracking_error_rad = 0.025f;
    Rig quick(quick_profile, bench_gains(), 1000000);
    quick.activate();
    quick.sample.angle_rad[YAW] = 0.028f;
    quick.sample.rate_rads[YAW] = 28.0f;
    quick.tick();
    equal<int>("clocks start at the arm", quick.output.degraded_axes, 0);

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

    // 10 mrad/s of gyro bias adds up to 100 mrad in 10 s, but only 0.5 mrad per window.
    Rig bias(guarded_profile(), bench_gains());
    bias.activate();
    bias.sample.rate_rads[ROLL] = 0.01f;
    for (int i = 0; i < 1900; i++) {
        bias.tick();
    }
    Command alive = bias.command(Mode::KEEP_ALIVE);
    bias.tick(&alive);
    for (int i = 0; i < 1900; i++) {
        bias.tick();
    }
    alive = bias.command(Mode::KEEP_ALIVE);
    bias.tick(&alive);
    for (int i = 0; i < 1900; i++) {
        bias.tick();
    }
    equal("slow drift is forgotten", bias.output.fault_bits, 0U);

    // Crossing +/- pi is a small change, not a turn.
    Profile profile = guarded_profile();
    profile.axis[YAW].continuous = true;
    profile.axis[YAW].min_rad = profile.axis[YAW].max_rad = 0.0f;
    Rig seam(profile, bench_gains());
    seam.sample.angle_rad[YAW] = 3.1f;
    seam.activate();
    command = seam.command(Mode::RATE, 1000000);
    command.rate_rads[YAW] = 1.0f;
    for (int i = 0; i < 100; i++) {
        seam.sample.angle_rad[YAW] = seam.output.setpoint_rad[YAW];
        seam.sample.rate_rads[YAW] = i ? 1.0f : 0.0f;
        seam.tick(i ? nullptr : &command);
    }
    equal("crossing the wrap", seam.output.fault_bits, 0U);
    yes("it did cross", seam.output.setpoint_rad[YAW] < 0.0f);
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

    // The probe must respect the 20% start-up limit as well.
    Rig probed(profile, bench_gains(10.0f));
    probed.activate();
    float strongest = 0.0f;
    bool probing = false;
    for (int i = 0; i < 100; i++) {
        probed.sample.rate_rads[YAW] = -1.0f;
        probed.sample.angle_rad[YAW] -= 0.001f;
        probed.tick();
        strongest = fmaxf(strongest, fabsf(probed.output.axis[YAW].torque_nm));
        probing = probing || probed.output.probing;
    }
    yes("a probe ran", probing);
    near("a probe keeps the start-up limit", strongest, 0.1, 1e-7);

    // 7.5 mN m is below 10% of the 100 mN m start-up limit, so it did not move the joint.
    Rig drifting(profile, bench_gains(0.5f));
    drifting.activate();
    command = drifting.command(Mode::RATE, 1000000);
    command.rate_rads[PITCH] = 1.0f;
    for (int i = 0; i < 60; i++) {
        const float lag = drifting.output.setpoint_rad[PITCH] - 0.015f;
        drifting.sample.rate_rads[PITCH] = lag > 0.0f ? 1.0f : 0.0f;
        drifting.sample.angle_rad[PITCH] = lag > 0.0f ? lag : 0.0f;
        drifting.tick(i ? nullptr : &command);
    }
    yes("drift under a weak demand proves nothing", (drifting.output.unproven_axes & axis_bit(PITCH)) != 0);
}

// Scripted joints against a steady positive demand of about 0.35 N m, without a hold.
struct Probe_Rig : Rig {
    explicit Probe_Rig(uint8_t axes = axis_bit(YAW)) : Rig(guarded_profile(), bench_gains())
    {
        activate();
        Command command = this->command(Mode::ANGLE, 1000000, axes);
        command.angle_rad[PITCH] = command.angle_rad[YAW] = 0.35f;
        for (int i = 0; i < 36; i++) {
            tick(i ? nullptr : &command);
        }
    }

    void move(uint8_t axis, float rate_rads)
    {
        sample.rate_rads[axis] = rate_rads;
        sample.angle_rad[axis] += rate_rads * 0.001f;
    }

    // Ticks at 1 rad/s against the demand until a probe starts.
    int until_probe(uint8_t axis, int limit = 300)
    {
        int ticks = 0;
        while (!output.probing && ticks < limit) {
            move(axis, -1.0f);
            tick();
            ticks++;
        }
        return ticks;
    }
};

void test_probe()
{
    Probe_Rig turned;
    for (int i = 0; i < 60; i++) {
        turned.move(YAW, 1.0f);
        turned.tick();
    }
    near("50 mrad counts from the turning point", turned.until_probe(YAW), 51, 2);
    near("the probe turns the demand around", turned.output.axis[YAW].torque_nm, -0.5, 0);

    // A lagging speed sensor shows our old push for 4 ms more. The joint then comes back.
    Probe_Rig lagging;
    lagging.until_probe(YAW);
    float rate = -1.0f;
    for (int i = 1; i <= 4; i++) {
        lagging.move(YAW, rate -= 0.12f);
        lagging.tick();
    }
    yes("sensor lag does not end the probe", lagging.output.probing);
    for (int i = 0; i < 30 && !lagging.output.fault_bits; i++) {
        lagging.move(YAW, rate += 0.2f);
        lagging.tick();
    }
    equal("the returning joint latches", lagging.output.fault_bits, fault_bit(Fault::OPPOSED));

    // A push that the turned demand first brakes: 1 to 0.5 rad/s, then up again by 0.35.
    Probe_Rig pushed;
    pushed.until_probe(YAW);
    rate = -1.0f;
    for (int i = 1; i <= 15; i++) {
        pushed.move(YAW, rate += i <= 10 ? 0.05f : -0.1f);
        pushed.tick();
    }
    no("speed gained since the slowest moment ends it", pushed.output.probing);
    equal("without a fault", pushed.output.fault_bits, 0U);

    // A full recovery makes the next suspicion as quick as the first.
    Rig again(guarded_profile(), bench_gains());
    again.activate();
    int first = 0;
    for (int round = 0; round < 2; round++) {
        int ticks = 0;
        while (!again.output.probing && ticks < 300) {
            again.sample.rate_rads[YAW] = -1.0f;
            again.sample.angle_rad[YAW] -= 0.001f;
            again.tick();
            ticks++;
        }
        if (!round) {
            first = ticks;
        }
        near("travel before a probe", ticks, first, 1);
        for (int i = 0; i < 160 && again.output.probing; i++) {  // no verdict, so it times out
            again.sample.rate_rads[YAW] = 0.0f;
            again.tick();
        }
        for (int i = 0; i < 400; i++) {
            const bool away = again.sample.angle_rad[YAW] < -0.0005f;
            again.sample.rate_rads[YAW] = away ? 1.0f : 0.0f;
            again.sample.angle_rad[YAW] += away ? 0.001f : 0.0f;
            again.tick();
        }
        equal("push is no fault", again.output.fault_bits, 0U);
    }

    // Braking. From 2 rad/s at 35 rad/s2 the joint needs 57 mrad, but halves its speed in 43.
    Probe_Rig braking;
    bool probed = false;
    for (rate = -2.0f; rate < 0.0f; rate += 0.035f) {
        braking.move(YAW, rate);
        braking.tick();
        probed = probed || braking.output.probing;
    }
    no("a stop that sheds half the speed is healthy", probed);

    // The same counts from the highest speed: 1 to 3 rad/s, then below half of it.
    Probe_Rig peak;
    probed = false;
    for (int i = 0; i < 45; i++) {
        peak.move(YAW, i < 10 ? -1.0f - 0.2f * static_cast<float>(i + 1) : i < 15 ? -3.0f + 0.32f * static_cast<float>(i - 9) : -1.4f);
        peak.tick();
        probed = probed || peak.output.probing;
    }
    no("slowing counts from the peak", probed);
}

// A probe on yaw takes pitch along only if pitch also runs against a real demand.
void test_joint_probe()
{
    struct { const char *name; int ticks; float rate_rads; bool joins; } const cases[] = {
        {"against its demand", 40, 0.15f, true},
        {"with a 2% demand", 5, 0.15f, false},
        {"at 50 mrad/s", 40, 0.05f, false},
        {"along its demand", 40, -0.15f, false},
    };
    for (const auto &item : cases) {
        Probe_Rig rig;
        for (int tick = 1; tick <= 60 && !rig.output.probing; tick++) {
            rig.move(PITCH, tick <= item.ticks ? 2.0f : tick > 44 ? item.rate_rads : 0.0f);
            rig.move(YAW, -1.0f);
            rig.tick();
        }
        yes(item.name, rig.output.probing);
        near("joins", rig.output.axis[PITCH].torque_nm >= 0.5f, item.joins, 0);
    }

    // Yaw starts 3 ms later. That must not restart pitch, which is already coming back.
    Probe_Rig both(axis_bit(PITCH) | axis_bit(YAW));
    int pitch_probe = 0, tick = 0;
    while (!both.output.fault_bits && tick < 200) {
        tick++;
        if (!pitch_probe && both.output.axis[PITCH].torque_nm == -0.5f) {
            pitch_probe = tick;
        }
        both.move(PITCH, pitch_probe ? 0.5f : -1.0f);
        both.move(YAW, tick > 3 ? -1.0f : 0.0f);
        both.tick();
    }
    equal("returning joint latches", both.output.fault_bits, fault_bit(Fault::OPPOSED));
    near("2.5 mrad at 0.5 rad/s", tick - pitch_probe, 5, 1);
}

// A wind that turns a continuous yaw for 8 s. Probes get rarer, but never stop.
void test_steady_push()
{
    Profile profile = guarded_profile();
    profile.axis[YAW].continuous = true;
    profile.axis[YAW].min_rad = profile.axis[YAW].max_rad = 0.0f;
    profile.lease_us = 100000000;
    Rig rig(profile, bench_gains(2.0f));
    rig.activate();
    int since = 0, longest = 0;
    float weakest = 1.0f;
    for (int i = 0; i < 8000; i++) {
        rig.sample.rate_rads[YAW] = -1.0f;
        rig.sample.angle_rad[YAW] = wrap_angle(rig.sample.angle_rad[YAW] - 0.001f);
        rig.tick();
        since = rig.output.probing ? 0 : since + 1;
        longest = since > longest ? since : longest;
        if (rig.output.probing) {
            weakest = fminf(weakest, fabsf(rig.output.axis[YAW].torque_nm));
        }
    }
    equal("an endless push is no runaway", rig.output.fault_bits, 0U);
    near("longest wait is 8 x 50 mrad", longest, 400, 10);
    equal<int>("the axis is degraded", rig.output.degraded_axes, axis_bit(YAW));
    near("a probe still uses full demand", weakest, 0.5, 0);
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
    {"CORE-DRIVE", "drive_faults", test_drive_faults},
    {"CORE-SAMPLE", "sample_boundaries", test_sample_boundaries},
    {"CORE-TIME", "time", test_time},
    {"CORE-FAULT", "fault_priority", test_fault_priority},
    {"CORE-LEASE", "rate_expiry", test_rate_expiry},
    {"CORE-LEASE", "lease_expiry", test_lease_expiry},
    {"CORE-LEASE", "ownership", test_ownership},
    {"CORE-COMMAND", "bad_commands", test_bad_commands},
    {"CORE-COMMAND", "command_boundaries", test_command_boundaries},
    {"CORE-PID", "saturation", test_saturation},
    {"CORE-PID", "reference_pid", test_reference_pid},
    {"CORE-TRAJECTORY", "trajectory_limits", test_trajectory_limits},
    {"CORE-TRAJECTORY", "yield", test_yield},
    {"CORE-TRAJECTORY", "mode_change", test_mode_change},
    {"CORE-TRAJECTORY", "continuous_yaw", test_continuous_yaw},
    {"CORE-PROTECTION", "reversed_or_pushed", test_reversed_or_pushed},
    {"CORE-PROTECTION", "probe", test_probe},
    {"CORE-PROTECTION", "joint_probe", test_joint_probe},
    {"CORE-PROTECTION", "steady_push", test_steady_push},
    {"CORE-PROTECTION", "reversed_on_a_stop", test_reversed_on_a_stop},
    {"CORE-PROTECTION", "held_and_released", test_held_and_released},
    {"CORE-PROTECTION", "hold_limits", test_hold_limits},
    {"CORE-PROTECTION", "rearm_after_hold", test_rearm_after_hold},
    {"CORE-PROTECTION", "join_while_probing", test_join_while_probing},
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
