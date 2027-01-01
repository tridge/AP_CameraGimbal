// Start order, tick supervision and the main loop.
#include "../../drivers/heater_control.h"
#include "../../drivers/supervisor.h"
#include "board.h"
#include "boot_guard.h"
#include "registers.h"
#include "retained.h"

namespace Siyi_A8 {

namespace {

enum Main_Step : uint32_t { STEP_UARTS = 1, STEP_LINKS = 2, STEP_ADC = 4, STEP_HEATER = 8, ALL_STEPS = 15 };

constexpr uint32_t CHECK_US = 20000;            // heater, LEDs and watchdog at 50 Hz
constexpr uint32_t HEALTHY_US = 5000000;
constexpr uint32_t CONTROL_STALL_US = 2000;
constexpr uint32_t SLOW_CONTROL_STALL_US = 10000;  // internal oscillator, motors inhibited
constexpr uint32_t MAIN_STALL_US = 50000;
constexpr uint32_t SENSOR_STALL_US = 50000;

Calibration calibration;
Gimbal::Heater_Control heater;
Gimbal::Supervisor supervisor;
volatile uint32_t control_ticks;
volatile uint32_t main_passes;
uint32_t tick_divider;
volatile bool proof_recorded;
Tick_Timing timing;  // each field has one writer

// Tick interrupt state
uint32_t seen_control, seen_main, seen_sensors;
uint32_t control_quiet_us, main_quiet_us, sensor_quiet_us;

void keep_largest(uint16_t &largest, uint32_t value)
{
    value = value < 0xFFFF ? value : 0xFFFF;
    largest = value > largest ? static_cast<uint16_t>(value) : largest;
}

// Cycles since the tick timer last wrapped.
uint32_t since_wrap()
{
    return reg32(SYST_LOAD) - reg32(SYST_VAL);
}

// Time since a counter last moved.
uint32_t quiet_time(uint32_t counter, uint32_t &seen, uint32_t &quiet_us)
{
    quiet_us = counter == seen ? quiet_us + clock_state.tick_us : 0;
    seen = counter;
    return quiet_us;
}

Sensor_Frame copy_frame()
{
    const uint32_t mask = mask_shared();
    const Sensor_Frame frame = sensors_latest();
    unmask_shared(mask);
    return frame;
}

void heater_step(uint64_t now)
{
    const Sensor_Frame frame = copy_frame();
    const float degc = static_cast<float>(frame.temperature_raw) / 132.48f + 25.0f;
    heater_output_set(heater.update(now, frame.time_us, frame.temperature_raw, degc,
                                    frame.imu_valid && calibration.heater_setting_valid));
}

#if SIYI_A8_USB_LOADER_ENTRY
// Stock treats 10 V or below as low.
bool supply_good(uint64_t now)
{
    const Adc_Frame &adc = adc_latest();
    return adc.time_us != 0 && now - adc.time_us < 200000 && adc.supply_v > 10.0f;
}
#endif

Gimbal::Progress progress(uint32_t steps)
{
    return {control_ticks, sensors_completed(), steps, false};
}

}  // namespace

bool usb_proof_recorded()
{
    return proof_recorded;
}

bool board_healthy()
{
    return supervisor.healthy();
}

Tick_Timing tick_timing()
{
    return timing;
}

}  // namespace Siyi_A8

using namespace Siyi_A8;

extern "C" {

// Highest priority. Starts the sensor read and watches everything below it, so that a
// stall is caught within milliseconds and not by the watchdog. Nothing masks it.
void tick_irq()
{
    keep_largest(timing.tick_late_cycles, since_wrap());
    tick_advance();
    if (!stack_intact()) {
        fault_raise(CAUSE_STACK_OVERFLOW);
    }
    if (!sensors_start()) {
        motor_off();
        reg32(SCB_ICSR) = ICSR_PENDSV;  // control still runs, on a stale frame
    }
    const uint32_t control_limit = clock_state.crystal_ok ? CONTROL_STALL_US : SLOW_CONTROL_STALL_US;
    if (quiet_time(control_ticks, seen_control, control_quiet_us) >= control_limit) {
        fault_raise(CAUSE_CONTROL_STALL);
    }
    if (quiet_time(sensors_completed(), seen_sensors, sensor_quiet_us) >= SENSOR_STALL_US) {
        fault_raise(CAUSE_SENSOR_STALL);
    }
    if (quiet_time(main_passes, seen_main, main_quiet_us) >= MAIN_STALL_US) {
        fault_raise(CAUSE_MAIN_STALL);
    }
    keep_largest(timing.main_gap_us, main_quiet_us);
}

// Above USB only, pended when all devices have been read.
void control_irq()
{
    const uint32_t began = tick_count();
    const Sensor_Frame frame = copy_frame();
    const uint64_t now = time_us();
    motor_tick(frame, now - frame.time_us < 2 * clock_state.tick_us);
    if (++tick_divider >= 1000 / clock_state.tick_us) {
        tick_divider = 0;
        integration_tick(now, frame);
    }
    control_ticks = control_ticks + 1;
    keep_largest(timing.control_done_us, (tick_count() - began) * clock_state.tick_us +
                                             since_wrap() / (clock_state.core_hz / 1000000));
}

void main_loop()
{
    heater_output_kill();  // pin low before the slow part of startup
    clock_init();
    pins_init();
    motor_init();
    heater_output_init();
    calibration_load(calibration);
    heater.init({calibration.heater_setpoint_degc, 8.0f, 72.0f, -35.0f, 100000, 1000000,
                 5000000, HEATER_OFF});
    uarts_init();
    adc_init();
    sensors_init();
    integration_init(calibration);
    tick_start();
    __asm volatile("cpsie i");

    const uint32_t ticks_per_check = CHECK_US / clock_state.tick_us;
    uint64_t next_check = time_us() + CHECK_US;
    uint32_t steps = 0;
    uint32_t blink = 0;
    uint32_t last_timeouts = 0;
    bool marked = false;
#if SIYI_A8_USB_LOADER_ENTRY
    proof_recorded = boot_guard_usb_proven();
#endif
    supervisor.init({ticks_per_check / 2, ticks_per_check / 2, ALL_STEPS, HEALTHY_US},
                    progress(0), time_us());

    watchdog_tighten();
    for (;;) {
        main_passes = main_passes + 1;
        uarts_poll();  // a link fault is never a reason to stop feeding
        steps |= STEP_UARTS;
        integration_poll(time_us());
        steps |= STEP_LINKS;
        adc_poll();
        steps |= STEP_ADC;

        const uint64_t now = time_us();
        if (now >= next_check) {
            next_check = now + CHECK_US;
            heater_step(now);
            steps |= STEP_HEATER;

            // A late transfer delays the healthy mark. Only lost sensor progress stops feeding.
            Gimbal::Progress seen = progress(steps);
            if (sensors_timeouts() != last_timeouts) {
                last_timeouts = sensors_timeouts();
                seen.disturbed = true;
            }
            const Gimbal::Verdict verdict = supervisor.check(seen, now);
            if (verdict.feed) {
                watchdog_feed();
            }
#if SIYI_A8_USB_LOADER_ENTRY
            // An image that no update could ever reach must not be trusted, and only a reply that
            // a host received proves that one can. Later a USB fault does not count against it.
            const bool recoverable = proof_recorded || (usb_entry_alive() && usb_host_served());
            if (verdict.feed && supervisor.healthy() && recoverable && !marked) {
                marked = true;
                boot_guard_mark_healthy(!motor_active() && supply_good(now));
                proof_recorded = boot_guard_usb_proven();
            }
#else
            (void)marked;
#endif
            steps = 0;

            blink = (blink + 1) % 50;
            board_health_update();
            const bool impaired = board_health_latest().overall != Status_Health::OK;
            leds_set(impaired && blink < 25, blink < 25);
        }
        __asm volatile("wfi");
    }
}

}  // extern "C"
