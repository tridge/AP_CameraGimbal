// Cortex-M4F image for size and instruction counts only. Never flashed.
// count_instructions.py writes `input`, then calls fixture_step once per tick.
#include "../boards/sim_a8_voltage/profile.h"
#include "../core/pointing.h"

using namespace Gimbal;

extern "C" {
extern uint32_t _stack_top;
Pointing fixture_pointing;
Pointing_Input fixture_input;
Output fixture_output;
uint8_t fixture_state;

__attribute__((used, noinline)) int fixture_init()
{
    Stabiliser_Config config{};
    config.tick_hz = 4000;
    config.neutral_count[ROLL] = 1330;
    config.neutral_count[PITCH] = 1611;
    config.neutral_count[YAW] = 1080;
    config.imu.accel_scale = {1.0f, 1.0f, 1.0f};
    config.imu.gyro_alignment = gyro_alignment(0.0f, 0.0f);
    fixture_input.imu_valid = true;
    fixture_input.calibrated_axes = ALL_AXES;
    fixture_input.encoder.valid_axes = ALL_AXES;
    return fixture_pointing.init(sim_a8_voltage_profile, sim_a8_voltage_gains, config) ? 1 : 0;
}

__attribute__((used, noinline)) void fixture_step(uint32_t tick, uint32_t noise)
{
    fixture_input.time_us = uint64_t{tick} * 250U;
    // A level camera with small changing noise on all words.
    for (uint8_t i = 0; i < 3; i++) {
        fixture_input.imu.accel[i] = static_cast<int16_t>((i == 1 ? 4096 : 0) + static_cast<int>((noise >> (3 * i)) & 7U) - 3);
        fixture_input.imu.gyro[i] = static_cast<int16_t>(static_cast<int>((noise >> (9 + 3 * i)) & 7U) - 3);
    }
    fixture_input.encoder.count[ROLL] = 1330;
    fixture_input.encoder.count[PITCH] = 1611;
    fixture_input.encoder.count[YAW] = 1080;
    if (tick % 80 == 0) {
        fixture_input.aircraft = {fixture_input.time_us, {1.0f, 0.0f, 0.0f, 0.0f}, true};
    }
    if (tick == 40) {
        fixture_pointing.arm(Source::VEHICLE);
    }
    // ArduPilot's rate of targets: horizon with vehicle yaw first, then a fixed heading.
    static Command command;  // not cleared here, which would count as part of the tick
    const bool send = tick % 400 == 0;
    if (send) {
        command.receipt_us = fixture_input.time_us;
        command.expiry_us = fixture_input.time_us + 1000000U;
        command.source = Source::VEHICLE;
        command.mode = Mode::ANGLE;
        command.axes = ALL_AXES;
        command.earth_axes = tick > 8000 ? uint8_t{7} : uint8_t{3};
        command.angle_rad[PITCH] = tick > 9000 ? 0.05f : 0.0f;
    }
    fixture_pointing.step(fixture_input, send ? &command : nullptr, fixture_output);
    fixture_state = static_cast<uint8_t>(fixture_pointing.status().state);
}

__attribute__((used)) void Reset_Handler()
{
    fixture_init();
    for (uint32_t tick = 1;; tick++) {
        fixture_step(tick, tick * 2654435761U);
    }
}

__attribute__((section(".vectors"), used)) const void *const vectors[] = {
    &_stack_top, reinterpret_cast<const void *>(Reset_Handler)};
}
