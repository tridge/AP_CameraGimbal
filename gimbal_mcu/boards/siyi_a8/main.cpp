// Start order, tick supervision and the main loop.
#include "../../drivers/heater_control.h"
#include "../../drivers/supervisor.h"
#include "board.h"
#include "boot_guard.h"
#include "control.h"
#include "registers.h"
#include "retained.h"

namespace Siyi_A8 {

namespace {

enum Main_Step : uint32_t { STEP_UARTS = 1, STEP_LINKS = 2, STEP_ADC = 4, STEP_HEATER = 8, ALL_STEPS = 15 };

constexpr uint32_t CHECK_US = 20000;            // heater, LEDs and watchdog at 50 Hz
constexpr uint32_t HEALTHY_US = 5000000;
constexpr uint32_t SLOW_CONTROL_STALL_US = 10000;  // internal oscillator, motors inhibited
constexpr uint32_t MAIN_STALL_US = 50000 + (RULES.needs_request ? 0 : RULES.control_stall_us);  // a pause of control holds it up too
constexpr uint32_t SENSOR_STALL_US = 50000;

Calibration calibration;
Gimbal::Heater_Control heater;
Gimbal::Supervisor supervisor;
volatile uint32_t control_ticks;
volatile uint32_t main_passes;

// Control runs: asked for by the interrupts, taken by control. Equal when it has finished.
volatile uint32_t control_wanted, control_finished, overruns;
volatile bool proof_recorded;
Tick_Timing timing;  // each field has one writer. tick_timing() adds control_done_us
volatile uint32_t control_done_cycles;

// Tick interrupt state
uint32_t seen_control, seen_main, seen_sensors;
uint32_t control_quiet_us, main_quiet_us, sensor_quiet_us;
uint32_t seen_frames, lost_frames;  // the second in a row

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

// Control that is still busy is not asked again: it skips this frame, which leaves the main
// loop time to run. The tick may cut
// into the sensor interrupt here: then both ask for the same run.
void request_control()
{
    if (control_finished != control_wanted) {
        overruns = overruns + 1;
        return;
    }
    control_wanted = control_wanted + 1;
    reg32(SCB_ICSR) = ICSR_PENDSV;
}

__attribute__((noinline)) Sensor_Frame copy_frame()  // the tests stop at it
{
    const uint32_t mask = mask_shared();
    const Sensor_Frame frame = sensors_latest();
    unmask_shared(mask);
    return frame;
}

void heater_step()
{
    const Sensor_Frame frame = copy_frame();
    const uint64_t now = time_us();  // after the copy, or the frame could be newer than now
    const float degc = static_cast<float>(frame.temperature_raw) / 132.48f + 25.0f;
    heater_output_set(heater.update(now, frame.time_us, frame.temperature_raw, degc,
                                    frame.imu_valid && calibration.heater_setting_valid));
}

#if SIYI_A8_USB_LOADER_ENTRY
// Stock treats 10 V or below as low.
bool supply_good(uint64_t now)
{
    const Adc_Frame &adc = adc_latest();
    return adc.time_us != 0 && age_us(now, adc.time_us) < 200000 && adc.supply_v > 10.0f;
}
#endif

Gimbal::Progress progress(uint32_t steps)
{
    return {control_ticks, sensors_completed(), steps, false};
}

}  // namespace

uint32_t control_overruns()
{
    return overruns;
}

// The motors follow every frame at once, whatever control is doing.
void sensors_ready_irq()
{
    motor_tick(sensors_latest(), true);
    request_control();
}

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
    Tick_Timing result = timing;
    keep_largest(result.control_done_us, control_done_cycles / (clock_state.core_hz / 1000000));
    return result;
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
    if (sensors_accepted() != seen_frames || tick_count() == 1) {
        seen_frames = sensors_accepted();
        lost_frames = 0;
    } else {
        if (++lost_frames > RULES.lost_frames_max) {
            motor_frame_lost();
        }
        request_control();  // on a stale frame, which it can tell
    }
    sensors_start();
    const uint32_t control_limit = clock_state.crystal_ok ? RULES.control_stall_us : SLOW_CONTROL_STALL_US;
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

// Above USB only. The tick, the sensor bus and the motors interrupt it at any point.
void control_irq()
{
    const uint32_t wanted = control_wanted;
    const uint32_t began = tick_count();
    const Sensor_Frame frame = copy_frame();
    integration_tick(time_us(), frame);
    control_ticks = control_ticks + 1;
    const uint32_t done = (tick_count() - began) * (reg32(SYST_LOAD) + 1) + since_wrap();
    control_done_cycles = done > control_done_cycles ? done : control_done_cycles;
    control_finished = wanted;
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
    uint32_t last_lost = 0;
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
            heater_step();
            steps |= STEP_HEATER;

            // A late transfer delays the healthy mark. Only lost sensor progress stops feeding.
            Gimbal::Progress seen = progress(steps);
            if (sensors_timeouts() != last_lost) {
                last_lost = sensors_timeouts();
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
                // The mark is one word, and a flight that ends with the power off still needs it,
                // so driven motors pause for it. An erase waits for a start with them at rest.
                const bool at_rest = control_reserve(true);
                const bool erase = motor_hold(false) && at_rest && supply_good(now);
                motor_hold(true);
                boot_guard_mark_healthy(erase);
                motor_release();
                if (at_rest) {
                    control_apply(nullptr);
                }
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
