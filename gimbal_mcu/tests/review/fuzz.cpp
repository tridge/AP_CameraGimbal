// Invariant fuzzer. fuzz <first seed> <count>. Random valid and hostile profiles, samples, commands
// and drive failures. Prints one line per broken invariant with its first seed and tick.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../core/controller.h"
#include "../../core/units.h"
#include "../../hal/actuator_group.h"
#include "board.h"

using namespace Gimbal;

namespace {

struct Random {
    uint64_t state;
    uint64_t next()
    {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    uint32_t below(uint32_t n) { return static_cast<uint32_t>(next() % n); }
    float real(float low, float high) { return low + (high - low) * static_cast<float>(next() >> 40) / 16777216.0f; }
    bool chance(float p) { return real(0.0f, 1.0f) < p; }
    float decade(float low, float high) { return powf(10.0f, real(low, high)); }
    float hostile()
    {
        const float values[] = {NAN, INFINITY, -INFINITY, 3.4e38f, -3.4e38f, 1e-45f, -0.0f, 1e30f, -1.0f, 0.0f};
        return values[below(10)];
    }
};

enum Kind { ENABLED_ON_FAULT, FAULT_NOT_LATCHED, REARM, BAD_DEMAND, TRAVEL_LEFT, MOVED_AFTER_EXPIRY, SPEED_JUMP,
            ACCEL_JUMP, SERVO_DEMAND_STEP, CONTROL_FAULT, DRIVE_ON, DRIVE_REARMED, DRIVE_FAULT_LOST, SHARED_STATE,
            REJECTED_RAN, DISARM_SKIPPED,
            CONTINUOUS_SERVO, SPARE_DRIVE, KINDS };
const char *const kind_names[KINDS] = {
    "enabled on a bad input", "bad input did not latch", "enabled without arm", "demand out of range",
    "setpoint outside travel", "moved after expiry", "setpoint speed limit", "setpoint acceleration limit",
    "servo demand step beyond speed limit", "control fault on healthy input in an accepted profile",
    "drive on after a failure or without permission", "drive re-enabled after a failure without arm",
    "drive failure not latched by the controller", "another instance changed the result", "rejected profile ran",
    "disarm never reached the output", "continuous servo accepted, then control fault",
    "drive outside the profile failed: not latched, others re-enabled without arm"};
unsigned long hits[KINDS];
uint64_t first_seed[KINDS];
int first_tick[KINDS];
uint64_t trace_seed = UINT64_MAX;  // third argument: print every tick of one seed
unsigned long active_ticks, accepted_profiles, faults_seen, expiries_seen, commands_accepted;

struct Drive {
    Actuator_Limits limits;
    bool on;
    bool healthy;
    bool refuse;
};
Drive &self(void *context) { return *static_cast<Drive *>(context); }
Status result(const Drive &drive) { return drive.refuse ? Status::FAILED : Status::OK; }
const Actuator_Ops drive_ops = {
    [](void *c) { return self(c).limits; },
    [](void *c) { self(c).on = false; return Status::OK; },
    [](void *c) { if (!self(c).refuse) { self(c).on = true; } return result(self(c)); },
    [](void *c, const Axis_Output &) { return result(self(c)); },
    [](void *c, uint64_t &) { return self(c).healthy ? Status::OK : Status::FAILED; }};

void make_profile(Random &random, Profile &profile, Gain_Set &gains, bool hostile)
{
    const Algorithm_Descriptor &algorithm = Controller::algorithm();
    const bool effort = algorithm.drive != Drive_Kind::POSITION;
    profile.period_us = 1000;
    profile.period_min_us = 500;
    profile.period_max_us = 1000 + random.below(4000);
    profile.sample_age_max_us = 1 + random.below(6000);
    profile.command_lifetime_max_us = 1000 + random.below(40000);
    profile.lease_us = profile.command_lifetime_max_us + random.below(40000);
    gains = {algorithm.id, algorithm.version, algorithm.gain_schema, algorithm.format, 1000, {}};
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        Axis_Profile &axis = profile.axis[i];
        if (random.chance(0.2f)) {
            continue;
        }
        axis.present = true;
        axis.continuous = random.chance(effort ? 0.25f : 0.02f);
        axis.drive = algorithm.drive;
        axis.inputs = static_cast<uint8_t>(algorithm.inputs | (random.chance(0.3f) ? INPUT_RATE : 0));
        if (!axis.continuous) {
            axis.min_rad = random.real(-6.0f, 5.0f);
            axis.max_rad = random.real(axis.min_rad, 6.0f);
            axis.centre_rad = random.real(axis.min_rad, axis.max_rad);
        }
        axis.travel_margin_rad = random.real(0.0f, 0.5f);
        axis.rate_max_rads = random.decade(-3.0f, 2.0f);
        axis.accel_max_radss = random.decade(-2.0f, 5.0f);
        axis.overspeed_rads = (axis.inputs & INPUT_RATE) ? axis.rate_max_rads * random.real(1.0f, 3.0f) : 0.0f;
        if (effort) {
            (algorithm.drive == Drive_Kind::TORQUE ? axis.torque_max_nm : axis.voltage_max_v) = random.decade(-3.0f, 1.0f);
            axis.protection = LENIENT;
            if (random.chance(0.3f)) {
                axis.protection.stall_error_rad = 0.01f;  // degraded and probing on random samples
                axis.protection.stall_us = axis.protection.tracking_us = axis.protection.recover_us = 20000;
                axis.protection.yield_error_rad = 0.05f;
                axis.protection.tracking_error_rad = 0.1f;
                axis.protection.degraded_demand = 0.4f;
                axis.protection.opposed_demand = axis.protection.opposed_travel_rad = 0.01f;
                axis.protection.probe_settle_us = 2000;
                axis.protection.probe_us = 10000;
                axis.protection.probe_speed_rads = 0.1f;
            }
            gains.axis[i] = {random.decade(-3.0f, 2.0f), random.decade(-3.0f, 2.0f), random.decade(-3.0f, 1.0f)};
        }
        if (hostile) {
            float *const fields[] = {&axis.min_rad, &axis.max_rad, &axis.centre_rad, &axis.travel_margin_rad,
                                     &axis.rate_max_rads, &axis.accel_max_radss, &axis.overspeed_rads,
                                     &axis.torque_max_nm, &gains.axis[i].kp, &gains.axis[i].ki, &gains.axis[i].kd};
            *fields[random.below(11)] = random.hostile();
        }
    }
}

bool same_angle(const Axis_Profile &axis, float a, float b, float tolerance)
{
    const float difference = fabsf(a - b);
    return difference <= tolerance || (axis.continuous && fabsf(difference - 2.0f * PI_F) <= tolerance);
}

// Returns a digest of every output field so two runs can be compared.
uint64_t run(uint64_t seed, bool crowd)
{
    Random random{seed};
    Random noise{~seed};
    Profile profile{};
    Gain_Set gains{};
    const bool hostile = random.chance(0.2f);
    make_profile(random, profile, gains, hostile);
    Controller controller;
    Controller neighbour;
    const bool accepted = controller.init(profile, gains) == Config_Error::NONE;
    if (crowd) {
        neighbour.init(profile, gains);
    }
    uint8_t present = 0;
    Drive drives[AXIS_COUNT]{};
    Actuator table[AXIS_COUNT]{};
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Axis_Profile &axis = profile.axis[i];
        present = static_cast<uint8_t>(present | (axis.present ? axis_bit(i) : 0));
        drives[i].healthy = true;
        drives[i].limits = {Controller::algorithm().drive, -3.5e0f * 2, 3.5e0f * 2};
        if (const float limit = demand_limit(axis); limit != 0.0f) {
            drives[i].limits = {axis.drive, -limit, limit};
        }
        if (axis.present || random.chance(0.3f)) {
            table[i] = {&drives[i], &drive_ops};
        }
    }
    Actuator_Group group;
    group.init(table);

    int tick = 0;
    const auto hit = [&](Kind kind) {
        if (crowd) {
            return;
        }
        if (!hits[kind]++ || tick < first_tick[kind]) {
            first_seed[kind] = seed;
            first_tick[kind] = tick;
        }
    };
    if (!crowd) {
        accepted_profiles += accepted;
    }

    const uint64_t starts[] = {0, 1000, 5000000000ULL, UINT64_MAX - 200000};
    uint64_t now = starts[random.below(4)], last_now = now, last_sample = 0, digest = 1469598103934665603ULL;
    uint64_t expiry = 0;
    uint8_t moving = 0, drive_faults = 0;
    bool has_sample = false, tripped = false, spare_tripped = false;
    float angle[AXIS_COUNT];
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Axis_Profile &axis = profile.axis[i];
        angle[i] = axis.continuous ? random.real(-PI_F, PI_F) : random.real(axis.min_rad, axis.max_rad);
    }
    Output output{};
    Output before{};
    const float bad = random.chance(0.5f) ? 0.002f : 0.03f;
    for (; tick < 600; tick++) {
        bool armed = false, disarmed = false;
        if (random.chance(0.02f)) {
            disarmed = controller.state() == State::ACTIVE;
            controller.disarm();
        }
        if (controller.state() == State::FAULT && random.chance(0.3f) && controller.clear_fault()) {
            has_sample = false;
        }
        if (random.chance(0.01f)) {
            controller.enter_update();
        }
        if (random.chance(0.2f) && controller.leave_update()) {
            has_sample = false;
        }
        if (random.chance(0.3f)) {
            armed = controller.arm(static_cast<Source>(random.below(6)));
        }
        if (random.chance(0.01f)) {
            controller.disarm();
            armed = false;
        }
        const State entry = controller.state();

        uint32_t step_us = random.chance(0.1f) ? 500 + random.below(profile.period_max_us - 499) : 1000;
        now += step_us;
        if (random.chance(bad)) {
            const int64_t jumps[] = {-1000, -1001, -5000, 10000, 1LL << 32, 1LL << 62, -500};
            now += static_cast<uint64_t>(jumps[random.below(7)]);
        }
        Sample sample{};
        sample.time_us = now;
        if (random.chance(bad)) {
            sample.time_us += static_cast<uint64_t>(static_cast<int64_t>(random.below(12000)) - 10000);
        }
        sample.valid_axes = static_cast<uint8_t>(random.chance(bad) ? random.below(256) : present);
        sample.drive_fault_axes = drive_faults;
        sample.calibrated_axes = static_cast<uint8_t>(random.chance(bad) ? random.below(8) : present);
        const bool armable = entry == State::READY || entry == State::ACTIVE;
        bool broken = (armable && (~sample.calibrated_axes & present)) || now <= last_now || now - last_now < 500 || now - last_now > profile.period_max_us ||
                      sample.time_us > now || now - sample.time_us > profile.sample_age_max_us ||
                      (has_sample && sample.time_us < last_sample) || (~sample.valid_axes & present) ||
                      drive_faults;
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            const Axis_Profile &axis = profile.axis[i];
            const bool uses_rate = (axis.inputs & INPUT_RATE) != 0;
            const float low = axis.continuous ? -PI_F : axis.min_rad, high = axis.continuous ? PI_F : axis.max_rad;
            if (before.enabled_axes & axis_bit(i)) {
                angle[i] += 0.1f * remainderf(before.setpoint_rad[i] - angle[i], axis.continuous ? 2.0f * PI_F : 100.0f);
            }
            angle[i] = fminf(fmaxf(angle[i], low), high);
            sample.angle_rad[i] = random.chance(bad) ? random.hostile() : angle[i];
            sample.rate_rads[i] = random.chance(bad) ? random.hostile()
                                                     : random.real(-axis.overspeed_rads, axis.overspeed_rads);
            if (axis.present) {
                const float a = sample.angle_rad[i], r = sample.rate_rads[i];
                broken = broken || !(a >= low - axis.travel_margin_rad && a <= high + axis.travel_margin_rad) ||
                         (uses_rate && !(fabsf(r) <= axis.overspeed_rads));
            }
        }
        Command command{};
        const bool send = random.chance(0.15f);
        command.source = static_cast<Source>(random.chance(0.8f) ? 1 : random.below(7));
        command.mode = static_cast<Mode>(random.below(6));
        command.frame = random.chance(0.97f) ? Frame::JOINT : Frame::EARTH;
        command.axes = static_cast<uint8_t>(random.chance(0.8f) ? present : random.below(9));
        command.takeover = random.chance(0.3f);
        command.receipt_us = now - random.below(random.chance(0.2f) ? 3000 : 1);
        command.expiry_us = command.receipt_us + 1 + random.below(profile.command_lifetime_max_us + 5);
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            const Axis_Profile &axis = profile.axis[i];
            command.angle_rad[i] = random.chance(bad) ? random.hostile() : random.real(-7.0f, 7.0f);
            command.rate_rads[i] = random.chance(bad) ? random.hostile()
                                                      : random.real(-1.5f, 1.5f) * axis.rate_max_rads;
        }

        controller.step(now, sample, send ? &command : nullptr, output);
        if (crowd) {
            Output other;
            Sample odd = sample;
            odd.angle_rad[noise.below(3)] = noise.real(-1.0f, 1.0f);
            if (noise.chance(0.1f)) { neighbour.clear_fault(); neighbour.arm(Source::WEB); }
            neighbour.step(now + noise.below(3), odd, noise.chance(0.5f) ? &command : nullptr, other);
        }
        const uint64_t dt_us = now - last_now;
        last_now = now;
        if (entry != State::BOOT && sample.time_us <= now &&
            !(has_sample && sample.time_us < last_sample)) {
            last_sample = sample.time_us;
            has_sample = true;
        }

        const bool updating = entry == State::UPDATE_PENDING;
        const bool late = dt_us > profile.period_max_us;  // allowed while flash writes pause the loop
        const bool on = output.enabled_axes != 0;
        const bool was_on = before.enabled_axes != 0;
        if (!accepted) {
            if (on || !(output.fault_bits & fault_bit(Fault::CONFIG))) {
                hit(REJECTED_RAN);
            }
        }
        if (!on) {
            for (const Axis_Output &axis : output.axis) {
                if (axis.kind != Drive_Kind::NONE || axis.torque_nm != 0.0f || axis.rate_rads != 0.0f ||
                    axis.position_rad != 0.0f || axis.voltage_v != 0.0f) {
                    hit(BAD_DEMAND);
                }
            }
        }
        if (broken && on) {
            hit(ENABLED_ON_FAULT);
        }
        if (broken && entry != State::BOOT && !(updating && late) &&
            ((!updating && output.state != State::FAULT) || !output.fault_bits)) {
            hit(FAULT_NOT_LATCHED);
        }
        if (on && !was_on && !armed) {
            hit(REARM);
        }
        if (accepted && !broken && !hostile && (output.fault_bits & ~before.fault_bits & fault_bit(Fault::CONTROL))) {
            bool servo = false;
            for (const Axis_Profile &axis : profile.axis) {
                servo = servo || (axis.continuous && axis.drive == Drive_Kind::POSITION);
            }
            hit(servo ? CONTINUOUS_SERVO : CONTROL_FAULT);
        }
        if (disarmed && on) {
            hit(DISARM_SKIPPED);
        }
        const bool motion = output.command_result == Command_Result::ACCEPTED && command.mode != Mode::KEEP_ALIVE;
        if (!crowd) {
            active_ticks += on;
            faults_seen += output.state == State::FAULT && before.state != State::FAULT;
            commands_accepted += motion;
            expiries_seen += on && moving && now >= expiry && last_now - dt_us < expiry;
        }
        if (!was_on || !on || disarmed) {
            moving = 0;
            expiry = 0;
        }
        if (motion) {
            moving = command.mode == Mode::HOLD ? 0 : command.axes;
            expiry = command.expiry_us;
        }
        const float dt = static_cast<float>(dt_us) * 1e-6f;
        for (uint8_t i = 0; i < AXIS_COUNT && on; i++) {
            const Axis_Profile &axis = profile.axis[i];
            const Axis_Output &demand = output.axis[i];
            const bool enabled = (output.enabled_axes & axis_bit(i)) != 0;
            if (enabled != axis.present) {
                hit(BAD_DEMAND);
            }
            if (!axis.present) {
                continue;
            }
            const float setpoint = output.setpoint_rad[i], speed = output.setpoint_rads[i];
            const float low = axis.continuous ? -PI_F : axis.min_rad, high = axis.continuous ? PI_F : axis.max_rad;
            const float effort = axis.drive == Drive_Kind::TORQUE ? demand.torque_nm : demand.voltage_v;
            const float other = axis.drive == Drive_Kind::TORQUE ? demand.voltage_v : demand.torque_nm;
            const bool servo = axis.drive == Drive_Kind::POSITION;
            if (demand.kind != axis.drive || demand.rate_rads != 0.0f || (servo ? effort : demand.position_rad) != 0.0f || other != 0.0f ||
                (!servo ? !(fabsf(effort) <= demand_limit(axis)) : !(demand.position_rad >= low && demand.position_rad <= high))) {
                hit(BAD_DEMAND);
            }
            if (!(setpoint >= low && setpoint <= high) || !(fabsf(speed) <= axis.rate_max_rads)) {
                hit(TRAVEL_LEFT);
            }
            if (!was_on || disarmed) {
                continue;
            }
            const float last = before.setpoint_rad[i];
            if (trace_seed == seed && !crowd) {
                printf("tick %d axis %d hostile %d now %llu dt %llu motion %d mode %d moving %d expiry %llu measured %.9g setpoint %.9g -> %.9g "
                       "speed %.9g -> %.9g limits [%g %g] rate %g accel %g continuous %d\n", tick, i, hostile,
                       static_cast<unsigned long long>(now), static_cast<unsigned long long>(dt_us), motion,
                       static_cast<int>(command.mode), moving, static_cast<unsigned long long>(expiry),
                       static_cast<double>(sample.angle_rad[i]), static_cast<double>(last), static_cast<double>(setpoint),
                       static_cast<double>(before.setpoint_rads[i]), static_cast<double>(speed), static_cast<double>(low),
                       static_cast<double>(high), static_cast<double>(axis.rate_max_rads),
                       static_cast<double>(axis.accel_max_radss), axis.continuous);
            }
            const float reach = axis.rate_max_rads * dt * 1.001f + 2e-6f;
            const bool expired = (moving & axis_bit(i)) && now >= expiry;
            if (expired && !(output.degraded_axes & axis_bit(i)) && !(before.degraded_axes & axis_bit(i)) && (speed != 0.0f || (now - dt_us >= expiry && !same_angle(axis, setpoint, last, 0.0f)))) {
                hit(MOVED_AFTER_EXPIRY);
            }
            if (!same_angle(axis, setpoint, last, reach)) {
                hit(SPEED_JUMP);
            }
            if (!expired && !output.degraded_axes && !before.degraded_axes) {
                const float change = fabsf(speed - before.setpoint_rads[i]);
                if (change > axis.accel_max_radss * dt * 1.001f + 1e-5f * axis.rate_max_rads && !(speed == 0.0f && (setpoint == low || setpoint == high))) {
                    hit(ACCEL_JUMP);
                }
            }
            if (servo && !same_angle(axis, demand.position_rad, before.axis[i].position_rad, reach)) {
                hit(SERVO_DEMAND_STEP);
            }
        }

        // Drives fail at random. The group's result returns in the next sample.
        for (Drive &drive : drives) {
            drive.healthy = !random.chance(bad / 4);
            drive.refuse = random.chance(bad / 4);
        }
        if (on && !was_on && armed) {
            tripped = spare_tripped = false;
        }
        // A caller hands on exactly what apply() returned.
        const uint8_t reported = drive_faults;
        drive_faults = group.apply(output);
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            if (drives[i].on && (drive_faults || !(output.enabled_axes & axis_bit(i)))) {
                hit(DRIVE_ON);
            }
            if (drives[i].on && (tripped || spare_tripped)) {
                hit(tripped ? DRIVE_REARMED : SPARE_DRIVE);
            }
        }
        if (reported && entry != State::BOOT && entry != State::UPDATE_PENDING && accepted &&
            !(output.fault_bits & fault_bit(Fault::DRIVE))) {
            hit(DRIVE_FAULT_LOST);
        }
        tripped = tripped || drive_faults;
        spare_tripped = spare_tripped || (drive_faults & ~present);

        uint32_t words[20] = {static_cast<uint32_t>(output.state), output.enabled_axes, output.fault_bits,
                              static_cast<uint32_t>(output.command_result), static_cast<uint32_t>(output.lease_source),
                              static_cast<uint32_t>(output.stop_reason), output.saturated_axes,
                              static_cast<uint32_t>(output.fault_time_us)};
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            memcpy(&words[8 + 4 * i], &output.setpoint_rad[i], 4);
            memcpy(&words[9 + 4 * i], &output.setpoint_rads[i], 4);
            const float effort = output.axis[i].torque_nm + output.axis[i].voltage_v;
            memcpy(&words[10 + 4 * i], &effort, 4);
            memcpy(&words[11 + 4 * i], &output.axis[i].position_rad, 4);
        }
        for (const uint32_t word : words) {
            digest = (digest ^ word) * 1099511628211ULL;
        }
        before = output;
    }
    return digest;
}

}  // namespace

int main(int argc, char **argv)
{
    const uint64_t first = argc > 1 ? strtoull(argv[1], nullptr, 10) : 0;
    const uint64_t count = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1000;
    if (argc > 3) {
        trace_seed = strtoull(argv[3], nullptr, 10);
    }
    for (uint64_t seed = first; seed < first + count; seed++) {
        if (run(seed, false) != run(seed, true)) {
            if (!hits[SHARED_STATE]++) {
                first_seed[SHARED_STATE] = seed;
            }
        }
    }
    printf("seeds %llu+%llu profiles accepted %lu active ticks %lu faults %lu motion commands %lu expiries %lu\n",
           static_cast<unsigned long long>(first), static_cast<unsigned long long>(count), accepted_profiles,
           active_ticks, faults_seen, commands_accepted, expiries_seen);
    bool failed = false;
    for (int kind = 0; kind < KINDS; kind++) {
        if (hits[kind]) {
            failed = true;
            printf("BROKEN %s: %lu, e.g. seed %llu tick %d\n", kind_names[kind], hits[kind],
                   static_cast<unsigned long long>(first_seed[kind]), first_tick[kind]);
        }
    }
    return failed;
}
