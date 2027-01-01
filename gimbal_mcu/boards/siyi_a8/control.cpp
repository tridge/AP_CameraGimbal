#include "control.h"

#include <new>

#include "boot_guard.h"
#include "board_profile.h"
#include "retained.h"
#include "rules.h"

namespace Siyi_A8 {

using namespace Gimbal;

namespace {

// Built in place at start. Ordinary objects would need constructors or 5 KB of flash.
alignas(Pointing) uint8_t pointing_memory[sizeof(Pointing)];
alignas(Protocol::Reporter) uint8_t reporter_memory[sizeof(Protocol::Reporter)];
Pointing &pointing = *reinterpret_cast<Pointing *>(pointing_memory);
alignas(Stabiliser_Config) uint8_t setup_memory[sizeof(Stabiliser_Config)];
Stabiliser_Config &setup = *reinterpret_cast<Stabiliser_Config *>(setup_memory);
Protocol::Reporter &reporter = *reinterpret_cast<Protocol::Reporter *>(reporter_memory);

float gyro_table[GYRO_TABLE_SIZE][3];
uint8_t calibrated_axes;
bool profile_accepted;  // the core took the profile and calibration

constexpr Encoder ENCODER_OF[AXIS_COUNT] = {ENCODER_ROLL, ENCODER_PITCH, ENCODER_YAW};

// Written by the main loop under hold_control()
Command command;
Attitude vehicle;
bool has_command, disarm_wanted, reserved;

// Control only
Output output;
bool in_flight;     // the command has been passed on and has no result yet
bool asked;
uint32_t arm_wait_ms, ready_ms;
uint32_t last_tick, blind_steps;  // to keep the drives off after a pause
uint32_t steps;       // since the stabiliser began, which spreads its own work over four
Output answer;        // the one with the result of command, until it is reported
bool answered;
bool worked;         // ACTIVE since the last cleared fault or disarm
uint32_t idle_fault_ms;

// Written by control
Protocol::Status published;

class Hold {
public:
    Hold() : previous_(hold_control()) {}
    ~Hold() { unmask_shared(previous_); }
    Hold(const Hold &) = delete;
    Hold &operator=(const Hold &) = delete;

private:
    uint32_t previous_;
};

Pointing_Input read_input(uint64_t now_us, const Sensor_Frame &frame)
{
    Pointing_Input in{};
    in.time_us = now_us;
    const bool fresh = age_us(now_us, frame.time_us) < 2 * clock_state.tick_us;
    for (uint8_t i = 0; i < 3; i++) {
        in.imu.accel[i] = frame.accel_raw[i];
        in.imu.gyro[i] = frame.gyro_raw[i];
    }
    in.imu.temperature = frame.temperature_raw;
    in.imu_valid = fresh && frame.imu_valid;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        in.encoder.count[i] = frame.encoder_raw[ENCODER_OF[i]];
        if (fresh && frame.encoder_valid[ENCODER_OF[i]]) {
            in.encoder.valid_axes |= axis_bit(i);
        }
    }
    in.aircraft = vehicle;
    in.calibrated_axes = calibrated_axes;
    in.drive_fault_axes = motor_tripped() ? ALL_AXES : uint8_t{0};
    return in;
}

// The stabiliser spreads its own work over four steps, and this one has the least. Arming,
// commands and the report wait for it, up to 1 ms, or the worst step would not fit its budget.
constexpr uint32_t LIGHT_STEP = 3;

// A fault that stopped the motors stays until a new request or a disarm. One that came while
// nothing was driven, such as a sensor gap at start, goes away with its cause.
void clear_idle_fault()
{
    worked = worked || output.state == State::ACTIVE;
    if (output.state != State::FAULT || worked) {
        idle_fault_ms = 0;
    } else if (++idle_fault_ms >= 1000) {
        idle_fault_ms = 0;
        pointing.clear_fault();
    }
}

// Time in READY without a break before the motors may start. The core clears its counters with a
// fault, and its slowest check for dead or frozen sensors then needs 250 ms to see them again.
constexpr uint32_t JUDGED_MS = 300;
constexpr uint32_t REQUEST_MS = 1000;  // on a bench a request first clears the fault, and then expires

// Decides when to ask the core to arm. It still refuses unless every check has passed.
void decide_arming()
{
    const Motor_Follow follow = motor_follow();
    const bool requested = follow == Motor_Follow::ON_REQUEST;
    ready_ms = output.state == State::READY ? ready_ms + (ready_ms < JUDGED_MS ? 1 : 0) : 0;
    const bool may_arm = !motors_latched() && !reserved && ready_ms >= JUDGED_MS;

    if (!requested || output.state == State::FAULT || output.state == State::ACTIVE) {
        arm_wait_ms = 0;  // refused or done, never kept for later
    }
    if (requested && !asked) {
        pointing.clear_fault();
        worked = false;
        arm_wait_ms = REQUEST_MS;
    }
    asked = requested;
    if (follow == Motor_Follow::NO && output.state == State::ACTIVE) {
        pointing.disarm();
    }
    if (arm_wait_ms != 0) {
        arm_wait_ms--;
        if (may_arm) {
            pointing.arm(Source::CAMERA);
        }
    }
    // Only motion starts the motors, and only at the moment it arrives.
    if (follow == Motor_Follow::ON_COMMAND && has_command && !in_flight && command.mode != Mode::KEEP_ALIVE &&
        command.mode != Mode::HOLD && may_arm) {
        pointing.arm(command.source);
    }
}

void publish_demand(uint32_t tick)
{
    Motor_Demand demand{};
    demand.tick = tick;
    // The controller runs in one step of four, so it notices a pause up to three steps late.
    if ((tick - last_tick) * clock_state.tick_us > RULES.demand_max_us) {
        blind_steps = 4;
    }
    last_tick = tick;
    demand.enabled = output.enabled_axes == ALL_AXES && blind_steps == 0;
    blind_steps -= blind_steps != 0 ? 1 : 0;
    for (uint8_t i = 0; i < AXIS_COUNT && demand.enabled; i++) {
        demand.voltage_v[ENCODER_OF[i]] = Pointing::q_voltage(i, output.axis[i].voltage_v);
    }
    motor_demand(demand);
}

void publish_status(uint64_t now_us, uint64_t sampled_us)
{
    const Sample sample{};  // the pose comes from the stabiliser
    published = reporter.report(now_us, sample, answered ? &command : nullptr, answered ? answer : output,
                                Protocol::Mounting::UNKNOWN);
    if (answered) {
        answered = in_flight = has_command = false;
    }
    Protocol::add_pointing(pointing.status(), sampled_us, published);
    published.uncalibrated_axes = output.uncalibrated_axes;
}

}  // namespace

void control_init(const Calibration &calibration, const Profile &profile)
{
    new (pointing_memory) Pointing;
    new (reporter_memory) Protocol::Reporter;
    const Imu_Record &imu = calibration.imu;
    new (setup_memory) Stabiliser_Config{};
    setup.tick_hz = 4000;
    calibrated_axes = imu.valid ? ALL_AXES : uint8_t{0};
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const Joint_Calibration &joint = calibration.joint[ENCODER_OF[i]];
        setup.neutral_count[i] = static_cast<uint16_t>(joint.zero_counts);
        if (!joint.valid) {
            calibrated_axes &= static_cast<uint8_t>(~axis_bit(i));
        }
    }
    setup.imu.accel_scale = {1.0f, 1.0f, 1.0f};
    setup.imu.gyro_alignment = gyro_alignment(0.0f, 0.0f);
    if (imu.valid) {
        for (uint32_t degree = 0; degree < GYRO_TABLE_SIZE; degree++) {
            for (uint32_t axis = 0; axis < 3; axis++) {
                gyro_table[degree][axis] = imu.gyro_table[degree][axis];
            }
        }
        setup.imu.gyro_offset_table = gyro_table;
        setup.imu.gyro_offset_entries = GYRO_TABLE_SIZE;
        setup.imu.gyro_offset = {imu.gyro_offset[0], imu.gyro_offset[1], imu.gyro_offset[2]};
        setup.imu.accel_offset = {imu.accel_offset[0], imu.accel_offset[1], imu.accel_offset[2]};
        setup.imu.accel_scale = {imu.accel_scale[0], imu.accel_scale[1], imu.accel_scale[2]};
        setup.imu.gyro_alignment = gyro_alignment(imu.gyro_about_z_rad, imu.gyro_about_x_rad);
    }
    steps = 0;
    profile_accepted = pointing.init(profile, board_gains, setup);
}

// Without the crystal the core runs at 8 MHz. One step would take longer than a tick and
// starve everything else, and the motors are inhibited anyway.
void integration_tick(uint64_t now_us, const Sensor_Frame &frame)
{
    const uint32_t tick = tick_count();
    if (!clock_state.crystal_ok) {
        disarm_wanted = false;
        has_command = false;
        return;
    }
    if (disarm_wanted) {
        pointing.disarm();
        disarm_wanted = false;
        arm_wait_ms = 0;
        worked = false;
        has_command = false;
        in_flight = answered = false;
    }
    steps++;
    const bool light = (steps & 3) == LIGHT_STEP;
    bool pass = false;
    if (light) {
        clear_idle_fault();
        decide_arming();
        pass = has_command && !in_flight;
    }
    pointing.step(read_input(now_us, frame), pass ? &command : nullptr, output);
    in_flight = in_flight || pass;
    publish_demand(tick);
    if (in_flight && output.command_result != Command_Result::NONE) {
        answer = output;
        answered = true;
    }
    if (light) {
        publish_status(now_us, frame.time_us);
    }
}

Controller_Status integration_status()
{
    const Hold hold;
    return {static_cast<uint8_t>(output.state), static_cast<uint8_t>(profile_accepted ? 0 : 1), output.fault_bits};
}

bool control_command(const Command &next)
{
    const Hold hold;
    if (has_command || disarm_wanted) {
        return false;
    }
    command = next;
    has_command = true;
    return true;
}

void control_vehicle(const Attitude &attitude)
{
    const Hold hold;
    vehicle = attitude;
}

void control_disarm()
{
    const Hold hold;
    disarm_wanted = true;
}

bool control_disarmed()
{
    const Hold hold;
    return !disarm_wanted;
}

Protocol::Status control_status()
{
    const Hold hold;
    return published;
}

bool control_reserve(bool in_fault)
{
    const Hold hold;
    const bool idle = (output.state == State::BOOT || output.state == State::CHECKS || output.state == State::READY ||
                       (in_fault && output.state == State::FAULT)) &&
                      arm_wait_ms == 0 && !motor_active();
    reserved = idle;
    return idle;
}

void control_apply(const Profile *changed)
{
    const Hold hold;
    if (changed != nullptr) {
        steps = 0;
        profile_accepted = pointing.init(*changed, board_gains, setup);
        in_flight = answered = false;
        has_command = false;
    }
    reserved = false;
}

}  // namespace Siyi_A8
