// Hardware services of the A8 board. Main-loop context unless stated otherwise.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../../drivers/recovery.h"
#include "rules.h"

#ifndef SIYI_A8_MOTOR_UNLOCK
#define SIYI_A8_MOTOR_UNLOCK 0
#endif
// Optional extra step after the 50 percent off state. Off by default because the PA9
// polarity is unverified [driver_enable_polarity].
#ifndef SIYI_A8_OFF_DRIVES_PA9_LOW
#define SIYI_A8_OFF_DRIVES_PA9_LOW 0
#endif

// The heater gains are unmeasured and the sensors work without it, so it is an option.
#ifndef SIYI_A8_HEATER
#define SIYI_A8_HEATER 0
#endif

// TIM4 drives the heater and the yaw motor. An image with neither never touches it.
#define SIYI_A8_TIM4 (SIYI_A8_HEATER || SIYI_A8_MOTOR_UNLOCK)

// Links the USB driver, which defines usb_loader_entry(). Without it the image never
// marks itself healthy, and the boot guard returns it to the loader after eight starts.
#ifndef SIYI_A8_USB_LOADER_ENTRY
#define SIYI_A8_USB_LOADER_ENTRY 1
#endif

// Test builds only: stands in for the USB driver.
#ifndef SIYI_A8_TEST_UPDATE_ENTRY
#define SIYI_A8_TEST_UPDATE_ENTRY 0
#endif

namespace Siyi_A8 {

using Gimbal::Link_Health;

// Below every factory version, so that no host takes this for one or calls a return to
// stock a downgrade. The top byte is the product code.
constexpr uint32_t FIRMWARE_VERSION = 0x73000001;  // 0.0.1

// Clock and time
struct Clock_State {
    bool crystal_ok;      // false: running on the 8 MHz internal oscillator
    uint32_t core_hz;
    uint32_t apb1_hz;
    uint32_t tick_us;     // 250 normally, 1000 on the internal oscillator
};
extern Clock_State clock_state;
void clock_init();            // bounded, falls back to the internal oscillator
void tick_start();
void tick_advance();          // tick interrupt only
uint64_t time_us();           // monotonic, any context
uint32_t tick_count();
void delay_us(uint32_t us);

// Pins
void pins_init();
void pin_mode(uint32_t port, uint32_t pin, uint32_t mode);
void leds_set(bool red, bool green);  // active level unknown, so use blinking only

// Faults. Callable from any context, including before RAM is initialized.
[[noreturn]] void fault_raise(uint32_t cause);
bool stack_intact();
bool fault_recorded();        // the retained record is complete
bool board_healthy();         // the boot has passed its health check

// Watchdog
void watchdog_start();
void watchdog_tighten();  // from 2 s to 0.1 s, once the main loop runs
void watchdog_feed();

// Holds back every interrupt, the tick too. Only for the few writes that must not mix with a
// motor stop, see motor.cpp. masked-sections limits who uses it and for how long.
inline uint32_t mask_tick()
{
    uint32_t previous;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(previous) : : "memory");
    return previous;
}
inline void unmask_tick(uint32_t previous)
{
    __asm volatile("msr primask, %0" : : "r"(previous) : "memory");
}

// Shared data. Holds back the SPI and control interrupts but never the tick, which must
// be able to stop the motors. Data that the tick writes needs another method.
inline uint32_t mask_shared()
{
    uint32_t previous;
    __asm volatile("mrs %0, basepri\n msr basepri, %1\n isb" : "=&r"(previous) : "r"(0x40) : "memory");
    return previous;
}
constexpr uint32_t CONTROL_PRIORITY = 0x80;  // below the sensors at 0x40, above USB at 0xC0
// Holds back control (and USB) only. The sensor and motor interrupts go on.
inline uint32_t hold_control()
{
    uint32_t previous;
    __asm volatile("mrs %0, basepri\n msr basepri_max, %1\n isb" : "=&r"(previous) : "r"(CONTROL_PRIORITY) : "memory");
    return previous;
}
inline void unmask_shared(uint32_t previous)
{
    __asm volatile("msr basepri, %0" : : "r"(previous) : "memory");
}

// Sensors on SPI2. Setup is blocking and runs before the tick starts.
constexpr uint8_t ENCODER_COUNT = 3;
enum Encoder : uint8_t { ENCODER_YAW, ENCODER_ROLL, ENCODER_PITCH };
struct Sensor_Frame {
    uint64_t time_us;
    uint16_t encoder_raw[ENCODER_COUNT];  // 12 bits
    bool encoder_valid[ENCODER_COUNT];
    int16_t temperature_raw;
    int16_t accel_raw[3];
    int16_t gyro_raw[3];
    bool imu_valid;
};
void sensors_init();
// Tick interrupt. Starts a read of the IMU and all encoders. Returns false if the previous read
// had not finished, after aborting it.
void sensors_start();          // tick only
void sensors_ready_irq();      // in main.cpp, called from the sensor interrupt for every frame
bool sensors_running();
const Sensor_Frame &sensors_latest();  // control tick, or under mask_shared()
uint32_t sensors_completed();  // rounds, good or not
uint32_t sensors_accepted();   // rounds that gave a frame
uint32_t sensors_timeouts();   // rounds cut off late
uint32_t sensors_rejected();   // rounds that could not be trusted
bool imu_identified();
uint8_t imu_id();
// Encoder registers as they were at the start, read twice. A bit in same is set if both
// reads agreed. There is no write function: the registers hold the electrical zeros.
constexpr uint8_t ENCODER_REGISTERS = 32;
struct Encoder_Registers {
    uint8_t value[ENCODER_COUNT][ENCODER_REGISTERS];
    uint32_t same[ENCODER_COUNT];
    bool complete;  // the bus answered every transfer
};
const Encoder_Registers &encoder_registers();

// Serial ports. A fault stays in its port: the port is restarted a few times, then marked
// failed and retried once a second. Between retries it reads nothing and refuses writes.
enum Port : uint8_t { PORT_EXTERNAL, PORT_CAMERA, PORT_COUNT };
struct Port_Counters {
    uint32_t receive_overflows;   // receive gaps: unread bytes were dropped
    uint32_t transmit_overflows;  // refused transmit requests
    uint32_t line_errors;
    uint32_t restarts;            // after a stopped receiver or a stuck transmission
};
void uarts_init();
void uarts_poll();
Link_Health uart_health(Port port);
size_t uart_read(Port port, uint8_t *data, size_t capacity);
size_t uart_write(Port port, const uint8_t *data, size_t length);  // all or nothing
bool uart_wants_data(Port port);  // less than one transfer is waiting
const Port_Counters &uart_counters(Port port);

// ADC
constexpr uint8_t CURRENT_COUNT = 9;
struct Adc_Frame {
    uint64_t time_us;  // last complete scan, zero before the first
    uint16_t current_raw[CURRENT_COUNT];  // motor for each reading is unknown
    uint16_t supply_raw;
    float supply_v;    // filtered
};
void adc_init();
void adc_poll();  // restarts converters that stop
Link_Health adc_health();
const Adc_Frame &adc_latest();

// Calibration records. There is no write function.
struct Joint_Calibration {
    float zero_counts;
    bool valid;
};
// How old a time is. An interrupt may have stored it after the caller looked at the clock.
constexpr uint64_t age_us(uint64_t now, uint64_t then)
{
    return now > then ? now - then : 0;
}

constexpr uint32_t GYRO_TABLE_SIZE = 65;  // whole degrees from 0
struct Imu_Record {
    float gyro_table[GYRO_TABLE_SIZE][3];
    float gyro_offset[3], accel_offset[3], accel_scale[3];
    float gyro_about_x_rad, gyro_about_z_rad;
    bool valid;
};
struct Calibration {
    Joint_Calibration joint[ENCODER_COUNT];
    bool imu_factory_present;
    Imu_Record imu;
    float heater_setpoint_degc;
    bool heater_setting_valid;
};
enum class Record : uint8_t { SETTINGS, MOTOR, IMU_FACTORY, IMU_USER };
void calibration_load(Calibration &calibration);
bool record_read(Record record, size_t offset, void *data, size_t length);  // false if out of range
bool record_version_ok(Record record);

// Heater output, 0 to 1200 counts of on-time
void heater_output_init();
void heater_output_set(uint32_t on_counts);
void heater_output_kill();  // any context, permanent until reset
bool heater_output_killed();

// Motors
void motor_init();
void motor_off();           // any context. Counts as a trip if they were driven
bool motor_hold(bool pause);  // main loop. Nothing is driven from a true answer to motor_release(),
                              // for flash writes. Driven motors refuse, or with pause they wait
void motor_release();
bool motor_reduced();         // to stock's 2 V, after too much current for too long
void motor_stop();          // main loop, on request. Off, and no fault
bool motor_active();
void motor_frame_lost();  // tick, when too many frames in a row are missing
// Sensor interrupt, for every new frame. It interrupts control, so it uses the last complete
// demand, and turns the drives off when that gets old. Nothing else drives a motor.
void motor_tick(const Sensor_Frame &frame, bool healthy);
struct Motor_Demand {
    float voltage_v[ENCODER_COUNT];  // stock q voltage, positive towards lower counts
    bool enabled;
    uint32_t tick;  // tick_count() when the control step behind it began
};
void motor_demand(const Motor_Demand &demand);  // control, all or nothing
enum class Motor_Follow : uint8_t { NO, ON_REQUEST, ON_COMMAND };
Motor_Follow motor_follow();  // whether the controller may arm, and what for
bool motor_tripped();         // the drive refused. A fault to the controller

// Integration with the portable controller (control.cpp) and protocols (integration.cpp)
void integration_init(const Calibration &calibration);
void integration_tick(uint64_t now_us, const Sensor_Frame &frame);  // control, every frame
uint32_t control_overruns();  // sensor frames that control was too slow for
void integration_poll(uint64_t now_us);
struct Controller_Status {
    uint8_t state;         // Gimbal::State, 0xFF without a controller
    uint8_t config_error;
    uint32_t fault_bits;
};
Controller_Status integration_status();  // any context below control
uint32_t link_frames(Port port);         // valid frames received

// USB driver interface. The driver defines usb_loader_entry(), which the main loop calls on
// every pass. It services the device, hands an update request to request_loader(USB), and
// calls usb_entry_report() on each pass in which the device is initialized and able to take
// that request. A connected host is not needed for that. It calls usb_host_report() once a host
// has received the reply to a request. The healthy mark needs that, unless this image has it already.
extern "C" void usb_loader_entry(uint64_t now_us);
void usb_entry_report(uint64_t now_us);
bool usb_entry_alive();
void usb_host_report();
bool usb_host_served();     // since this start
bool usb_proof_recorded();  // in flash, since this image was installed

// Health for the STATUS message 6B/60 in include/apcam/gimbal_mcu_link.h, on the scale of
// its health byte. The message has room for overall only. A lost service degrades the
// board but never fails it, since stabilisation goes on. Controller faults are not included.
enum class Status_Health : uint8_t { UNKNOWN, OK, DEGRADED, FAILED };
struct Board_Health {
    Status_Health overall, external_link, camera_link, adc, usb;  // usb unknown: no driver
};
void board_health_update();  // main loop, 50 Hz
// Faults of this unit, for the installer and the camera link. Zero is good. Bits 0 to 7 are
// the board's, the rest the controller's. In a build with locked motors the controller refuses
// its incomplete profile on purpose, and that one is left out.
uint32_t unit_faults();

// Worst cases since the start
struct Tick_Timing {
    uint16_t tick_late_cycles;   // from the timer's wrap to the tick handler
    uint16_t control_done_us;    // from the same wrap to the end of the control pass
    uint16_t main_gap_us;        // without a pass of the main loop, in whole ticks
};
Tick_Timing tick_timing();
const Board_Health &board_health_latest();

// The only way for a protocol to enter the factory loader. The loader was proven to
// listen on USB alone: entered for a request from a serial link, it would strand the
// gimbal until someone connects USB. So only USB requests pass, with motors inactive.
enum class Request_Link : uint32_t { USB, EXTERNAL_UART, CAMERA_UART };
enum class Loader_Refusal : uint32_t { LINK, MOTORS_ACTIVE, FLASH };
Loader_Refusal request_loader(Request_Link link);  // returns only when refused

}  // namespace Siyi_A8
