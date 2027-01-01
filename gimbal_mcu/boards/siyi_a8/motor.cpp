// Motor outputs. The default build is locked: it holds no timer, compare or sleep-pin
// access for the motors, and every motor pin stays in the released state in which the
// factory loader leaves it. The bench build (SIYI_A8_MOTOR_UNLOCK=1) drives the stock
// registers, but only through the runtime gate below.
#include "board.h"
#include "limits.h"
#include "registers.h"
#include "retained.h"

#if SIYI_A8_MOTOR_UNLOCK
#include "../../drivers/commutation.h"
#endif

namespace Siyi_A8 {

#if !SIYI_A8_MOTOR_UNLOCK

void motor_off()
{
    constexpr uint8_t PORT_A_PINS[] = {1, 2, 3, 9}, PORT_B_PINS[] = {7, 8, 9};
    constexpr uint8_t PORT_C_PINS[] = {6, 7, 8, 9};
    reg32(RCC_APB2_EN) = reg32(RCC_APB2_EN) | APB2_AFIO | APB2_GPIO_ABCD;
    for (uint32_t pin : PORT_A_PINS) {  // pitch phases and NSLEEP
        pin_mode(GPIOA, pin, PIN_FLOATING);
    }
    for (uint32_t pin : PORT_B_PINS) {      // yaw phases
        pin_mode(GPIOB, pin, PIN_FLOATING);
    }
    for (uint32_t pin : PORT_C_PINS) {  // roll phases and the unknown PC9 output
        pin_mode(GPIOC, pin, PIN_FLOATING);
    }
}

void motor_init()
{
    motor_off();
}

void motor_stop()
{
}

void motor_frame_lost()
{
}

bool motor_active()
{
    return false;
}

bool motor_hold(bool)
{
    return true;
}

bool motor_reduced()
{
    return false;
}

void motor_release()
{
}

void motor_tick(const Sensor_Frame &, bool)
{
}

void motor_demand(const Motor_Demand &)
{
}

Motor_Follow motor_follow()
{
    return Motor_Follow::NO;
}

bool motor_tripped()
{
    return false;
}

#else

// Bench interface. Nothing in the firmware writes these: a debugger must supply every
// fact that the evidence leaves open before the gate can open.
enum Permit : uint32_t {
    PERMIT_ELECTRICAL_OFFSETS = 1,  // [electrical_offset_encoder] registers read and recorded
    PERMIT_WINDING_ORDER = 2,       // [yaw_winding_order] and the other two axes
    PERMIT_DRIVER = 4,              // [driver_part] [driver_enable_polarity] [driver_dead_time]
    PERMIT_SUPPLY = 8,              // [actual_motor_supply]
    PERMIT_ALL = 15,
};
extern "C" {
volatile uint32_t motor_bench_permits;
volatile uint32_t motor_bench_request;    // from 0 to a Request starts, 0 stops and clears a trip
volatile uint32_t motor_bench_deadline;   // FIXED only: tick_count() at which it expires
volatile float motor_bench_demand_v[ENCODER_COUNT];  // FIXED only
volatile uint32_t motor_trip_reasons;
}

enum Request : uint32_t { STOP = 0, FIXED = 1, CONTROLLER = 2 };

enum Trip : uint32_t {
    TRIP_PERMIT = 1,
    TRIP_CLOCK = 2,
    TRIP_UNHEALTHY = 4,     // switched off by the tick
    TRIP_ENCODER = 8,
    TRIP_SUPPLY = 16,
    TRIP_DEMAND = 64,
    TRIP_EXPIRED = 128,
    TRIP_CONTROL_LATE = 256,  // control has not finished a step for 1 ms. Bench only
    TRIP_FRAME_LOST = 1024,   // sensor frames late or damaged, see RULES.lost_frames_max
    TRIP_STOPPED = 512,       // the controller itself stopped. No fault of the drive
};

namespace {

enum class Stage : uint8_t { RELEASED, ACTIVE, TRIPPED };
volatile Stage stage;
volatile uint32_t off_calls;
bool new_request = true;  // motor_tick() only
volatile bool held;  // for a flash write, see motor_hold()
uint32_t off_seen;  // off_calls as the last update found it. motor_tick() only
uint32_t current_calls, current_checks, current_hits;
uint64_t readings_us;  // last good supply and current readings
volatile bool current_limited;
Motor_Demand latest;  // written by control under mask_shared()

bool demand_late()
{
    return (tick_count() - latest.tick) * clock_state.tick_us > RULES.demand_max_us;
}

// In flight a late demand only switches off until control is back. The core then decides, with the
// same setting, when to drive again. On a bench it is a trip, see check().
bool demand_enabled()
{
    return latest.enabled && (RULES.needs_request || !demand_late());
}

uint32_t request()
{
    return RULES.needs_request ? motor_bench_request : CONTROLLER;
}

struct Compares {
    Gimbal::Phase_Compares axis[ENCODER_COUNT];
};
const Compares ALL_OFF = {{{PHASE_OFF, PHASE_OFF, PHASE_OFF},
                           {PHASE_OFF, PHASE_OFF, PHASE_OFF},
                           {PHASE_OFF, PHASE_OFF, PHASE_OFF}}};

// The only function in the firmware that writes a motor compare register.
// Order and width follow stock: yaw TIM4 2-4, roll TIM3 1-3, pitch TIM2 2-4.
__attribute__((noinline)) void motor_write_compares(const Compares &compares)
{
    constexpr uint32_t FIRST[ENCODER_COUNT] = {TIM4 + TIM_CC2, TIM3 + TIM_CC1, TIM2 + TIM_CC2};
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        reg16(FIRST[i] + 0) = compares.axis[i].a;
        reg16(FIRST[i] + 4) = compares.axis[i].b;
        reg16(FIRST[i] + 8) = compares.axis[i].c;
    }
}

// Drives the motors, unless they were switched off since off_before was read. Nothing can come
// between the look and the writes. A stop that arrives in them waits for the last one, less than
// a microsecond, and then has the last word.
__attribute__((noinline)) bool motor_commit(const Compares &compares, uint32_t off_before)
{
    const uint32_t mask = mask_tick();
    const bool wanted = off_calls == off_before;
    if (wanted) {
        stage = Stage::ACTIVE;
        motor_write_compares(compares);
    }
    unmask_tick(mask);
    return wanted;
}

void timer_setup(uint32_t timer, uint32_t slave, uint32_t ccmod1, uint32_t enable)
{
    reg32(timer + TIM_CTRL1) = 0xA0;
    reg32(timer + TIM_CTRL2) = timer == TIM3 ? 0x10 : 0;
    reg32(timer + TIM_SMCTRL) = slave;
    reg32(timer + TIM_DINTEN) = 0;
    reg32(timer + TIM_PSC) = 0;
    reg32(timer + TIM_AR) = PWM_TOP;
    reg32(timer + TIM_CCMOD1) = ccmod1;
    reg32(timer + TIM_CCMOD2) = 0x7878;
    reg32(timer + TIM_CCEN) = enable;
}

// Stock's only step against too much current: any reading at the limit in a third of the checks of a
// window reduces every axis, for as long as later windows confirm it [current_monitor]. Which motor a
// reading belongs to is unknown. Called at 4 kHz, stock looks at 1 kHz.
void limit_current(const Adc_Frame &adc, bool good)
{
    if ((++current_calls & 3) != 0) {
        return;
    }
    bool high = false;
    for (uint16_t raw : adc.current_raw) {
        high = high || (good && raw >= Stock::CURRENT_CODE);
    }
    current_hits += high ? 1 : 0;
    current_checks++;
    if (current_hits >= Stock::CURRENT_HITS) {
        current_limited = true;
        current_hits = current_checks = 0;
    } else if (current_checks >= Stock::CURRENT_WINDOW) {
        current_limited = false;
        current_hits = current_checks = 0;
    }
}

float reduced(float volts)
{
    return volts > Stock::REDUCED_V ? Stock::REDUCED_V : volts < -Stock::REDUCED_V ? -Stock::REDUCED_V : volts;
}

uint32_t check(const Sensor_Frame &frame, bool healthy, const float (&demand_v)[ENCODER_COUNT])
{
    uint32_t trips = 0;
    if (motor_bench_permits != PERMIT_ALL) {
        trips |= TRIP_PERMIT;
    }
    if (!clock_state.crystal_ok) {
        trips |= TRIP_CLOCK;
    }
    if (!healthy) {
        trips |= TRIP_UNHEALTHY;
    }
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        const float demand = demand_v[i];
        if (!frame.encoder_valid[i]) {
            trips |= TRIP_ENCODER;
        }
        if (!(demand >= -10.0f && demand <= 10.0f)) {
            trips |= TRIP_DEMAND;
        }
    }
    if (request() == FIXED && static_cast<int32_t>(motor_bench_deadline - tick_count()) <= 0) {
        trips |= TRIP_EXPIRED;
    }
    if (demand_late()) {
        trips |= TRIP_CONTROL_LATE;
    }

    // A reading of zero or full scale is a dead sensor. Stock does nothing to the motors at a low
    // supply, and so does this. The supply never scales the demand: stock assumes 9 V.
    const Adc_Frame &adc = adc_latest();
    const uint64_t now = time_us();
    const bool good = adc.time_us != 0 && adc.supply_raw != 0 && adc.supply_raw < 4090;
    readings_us = good ? adc.time_us : readings_us;
    if (readings_us == 0 || age_us(now, readings_us) > RULES.readings_max_age_us) {
        trips |= TRIP_SUPPLY;
    }
    limit_current(adc, good && age_us(now, adc.time_us) <= 200000);
    return trips;
}

// Stock pin setup in stock order: NSLEEP high, then the phases [driver_enable] [log].
void connect_pins()
{
    reg32(GPIOA + GPIO_SET) = 1U << 9;
    pin_mode(GPIOA, 9, PIN_OUTPUT);
    for (uint32_t pin = 1; pin <= 3; pin++) {
        pin_mode(GPIOA, pin, PIN_ALTERNATE);
    }
    for (uint32_t pin = 7; pin <= 9; pin++) {
        pin_mode(GPIOB, pin, PIN_ALTERNATE);
    }
    for (uint32_t pin = 6; pin <= 9; pin++) {  // PC9 as stock has it [pc9_output]
        pin_mode(GPIOC, pin, PIN_ALTERNATE);
    }
}

}  // namespace

// The stock off state: 50 percent on all nine phases, so no voltage across a winding
// [shutdown_original]. The drivers stay awake and the motors brake.
__attribute__((noinline)) void motor_off()
{
    const uint32_t mask = mask_tick();  // no motor update between these
    off_calls = off_calls + 1;
    motor_write_compares(ALL_OFF);
    if (stage == Stage::ACTIVE) {
        stage = Stage::TRIPPED;
    }
    unmask_tick(mask);
#if SIYI_A8_OFF_DRIVES_PA9_LOW
    reg32(GPIOA + GPIO_SET) = 1U << (9 + 16);
#endif
}

// Timers run from boot at 50 percent, unconnected to the pins until the gate opens.
// Stock starts with compare 36 on every phase, which is equally free of winding voltage.
void motor_init()
{
    reg32(RCC_APB1_EN) = reg32(RCC_APB1_EN) | APB1_TIM2_3_4;
    reg_touch(RCC_APB1_EN);
    // Stock ends with 0x0F000C00 here, this port with 0x02000C00.
    //   11:10  11 in both: TIM3 on PC6 to PC9.
    //   26:24  debug pins. 010 is JTAG off and SWD on, which frees PB3, PB4 and PA15. Stock
    //          writes it too, then its remap helper sets the whole field to 111 with every
    //          later remap. On related parts that value has no defined meaning and was
    //          not confirmed for this one, and SWD is the last way to recover a unit.
    //   27     meaning unknown. Stock has 0 until that same helper sets it.
    //   rest   0 in both.
    reg32(AFIO_MAP) = AFIO_SWD_ONLY | AFIO_TIM3_FULL;
    timer_setup(TIM2, 0x26, 0x7800, 0x1110);
    timer_setup(TIM3, 0, 0x7878, 0x1111);
    timer_setup(TIM4, 0x26, 0x7878, 0x1111);
    motor_write_compares(ALL_OFF);
    reg32(TIM4 + TIM_CC1) = HEATER_OFF;
    reg32(TIM3 + TIM_CC4) = 9;
    reg32(TIM3 + TIM_CTRL1) = 0xA1;  // starts TIM2 and TIM4 as well
    stage = Stage::RELEASED;
}

bool motor_active()
{
    return stage == Stage::ACTIVE;
}

bool motor_reduced()
{
    return current_limited;
}

bool motor_hold(bool pause)
{
    const uint32_t mask = mask_shared();  // no motor update can come in between
    const bool driven = stage == Stage::ACTIVE;
    held = held || !driven || pause;
    if (driven && pause) {
        motor_write_compares(ALL_OFF);  // no trip: the next update after the release drives again
    }
    const bool answer = held;
    unmask_shared(mask);
    if (driven && pause) {
        for (uint32_t i = 0; i < 3000; i++) {  // outputs follow at the next carrier update
            __asm volatile("nop");
        }
    }
    return answer;
}

void motor_release()
{
    held = false;
}

void motor_stop()
{
    const uint32_t mask = mask_shared();
    if (stage == Stage::ACTIVE) {
        motor_trip_reasons = TRIP_STOPPED;
        motor_off();
    } else if (stage == Stage::TRIPPED && !RULES.needs_request) {
        motor_trip_reasons = TRIP_STOPPED;  // nobody can take back a request, so this clears the trip
    }
    unmask_shared(mask);
}

// A start that this cuts into sees off_calls change and is not made. It ends as UNHEALTHY.
void motor_frame_lost()
{
    if (stage == Stage::ACTIVE) {
        motor_trip_reasons = TRIP_FRAME_LOST;
    }
    motor_off();
}

void motor_demand(const Motor_Demand &demand)
{
    const uint32_t mask = mask_shared();
    latest = demand;
    unmask_shared(mask);
}

Motor_Follow motor_follow()
{
    if (motor_bench_permits != PERMIT_ALL || request() != CONTROLLER) {
        return Motor_Follow::NO;
    }
    return RULES.needs_request ? Motor_Follow::ON_REQUEST : Motor_Follow::ON_COMMAND;
}

bool motor_tripped()
{
    return stage == Stage::TRIPPED && motor_trip_reasons != TRIP_STOPPED;
}

void motor_tick(const Sensor_Frame &frame, bool healthy)
{
    const uint32_t off_before = off_calls;
    const bool stopped = off_before != off_seen;  // since the last update
    off_seen = off_before;
    const uint32_t wanted = request();
    if (wanted != FIXED && wanted != CONTROLLER) {
        if (stage != Stage::RELEASED) {
            motor_off();
            stage = Stage::RELEASED;
        }
        motor_trip_reasons = 0;
        new_request = true;
        return;
    }
    if (RULES.needs_request && new_request) {  // a debugger asked again after a DISARM
        motors_record(MOTORS_ALLOWED);
        new_request = false;
    }
    if (motors_latched()) {
        if (stage == Stage::ACTIVE) {
            motor_off();
            motor_trip_reasons = TRIP_STOPPED;
            stage = Stage::TRIPPED;
        }
        return;
    }
    if (stopped && stage == Stage::RELEASED) {
        return;  // too late to tell whether the stop was meant for this update
    }
    const bool follow = wanted == CONTROLLER;
    if (stage == Stage::TRIPPED) {
        if (motor_trip_reasons == 0) {
            motor_trip_reasons = TRIP_UNHEALTHY;  // the tick switched off
        }
        if (!RULES.needs_request && motor_trip_reasons == TRIP_STOPPED && !demand_enabled()) {
            stage = Stage::RELEASED;
        }
        return;
    }
    if (follow && !demand_enabled()) {
        if (stage == Stage::ACTIVE) {
            motor_off();
            motor_trip_reasons = TRIP_STOPPED;
            stage = Stage::TRIPPED;
        }
        return;
    }
    if (held) {
        return;
    }
    float demand_v[ENCODER_COUNT];
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        demand_v[i] = follow ? latest.voltage_v[i] : motor_bench_demand_v[i];
    }
    const uint32_t trips = check(frame, healthy, demand_v);
    if (trips != 0) {
        motor_off();
        motor_trip_reasons = trips;
        stage = Stage::TRIPPED;
        return;
    }
    Compares compares;
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        demand_v[i] = current_limited ? reduced(demand_v[i]) : demand_v[i];
        compares.axis[i] = Gimbal::commutate(frame.encoder_raw[i], demand_v[i]);
    }
    if (stage == Stage::RELEASED) {
        connect_pins();
    }
    if (!motor_commit(compares, off_before)) {
        stage = Stage::TRIPPED;  // and off since then
    }
}

#endif

}  // namespace Siyi_A8
