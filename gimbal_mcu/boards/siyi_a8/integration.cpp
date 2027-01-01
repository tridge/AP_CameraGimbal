// The only file that knows the portable controller and the protocols. Without gimbal_mcu/core
// the board runs its drivers alone.
//
// The protocols run on both serial links and report. Nothing they receive reaches a motor:
// they refuse motion, and loader entry is not a request they know.
#include "board.h"
#include "boot_guard.h"
#include "registers.h"

#if __has_include("core/controller.h")
#define HAVE_CONTROLLER 1
#include "core/controller.h"
#include <initializer_list>
#include <new>

#include "hal/hal.h"
#include "protocols/adapter.h"
#include "protocols/link.h"
#else
#define HAVE_CONTROLLER 0
#endif

extern "C" const uint8_t _build_id[20];

namespace Siyi_A8 {

#if HAVE_CONTROLLER

namespace {

constexpr float RAD_PER_COUNT = 6.283185307179586f / 4096.0f;
constexpr float RAD_PER_DEG = 0.017453292519943295f;

Gimbal::Controller controller;
Gimbal::Output output;
Calibration joints;
volatile Gimbal::Config_Error config_error;  // for a debugger
float last_angle[Gimbal::AXIS_COUNT];
uint64_t last_time_us;
Gimbal::Sample latest_sample;  // with output, written by the control tick

alignas(Gimbal::Protocol::Link) uint8_t link_memory[sizeof(Gimbal::Protocol::Link)];
Gimbal::Protocol::Link *link;
Gimbal::Protocol::Reporter reporter;
char build_text[APCAM_GMCU_VERSION + 1];
uint64_t link_updated_us;

// Version, kind and the start of the build ID, as the camera's web page shows it
void make_build_text()
{
    const char *const KIND = SIYI_A8_MOTOR_UNLOCK ? "-bench-" : "-diag-";
    constexpr char HEX[] = "0123456789abcdef";
    size_t n = 0;
    for (int shift = 16; shift >= 0; shift -= 8) {
        uint32_t part = FIRMWARE_VERSION >> shift & 0xFF;
        static_assert((FIRMWARE_VERSION & 0xFF) < 10 && (FIRMWARE_VERSION >> 8 & 0xFF) < 10 &&
                          (FIRMWARE_VERSION >> 16 & 0xFF) < 10, "one digit each");
        build_text[n++] = static_cast<char>('0' + part);
        build_text[n++] = '.';
    }
    n--;
    for (size_t i = 0; KIND[i] != 0; i++) {
        build_text[n++] = KIND[i];
    }
    for (size_t i = 0; i < 6; i++) {
        build_text[n++] = HEX[_build_id[i] >> 4];
        build_text[n++] = HEX[_build_id[i] & 15];
    }
}

// The controller's own health cannot be used: with locked motors it always refuses its
// profile. State and fault bits still say so.
uint8_t reported_health()
{
    return static_cast<uint8_t>(unit_faults() != 0 ? Status_Health::FAILED : board_health_latest().overall);
}

void link_service(uint64_t now_us)
{
    using Gimbal::Protocol::Link;
    uint8_t data[64];
    for (Port port : {PORT_EXTERNAL, PORT_CAMERA}) {
        for (uint8_t round = 0; round < 4; round++) {
            const size_t count = uart_read(port, data, sizeof(data));
            for (size_t i = 0; i < count; i++) {
                port == PORT_CAMERA ? link->receive_camera(data[i], now_us) : link->receive_external(data[i], now_us);
            }
            if (count < sizeof(data)) {
                break;
            }
        }
    }
    if (now_us - link_updated_us >= 1000) {
        link_updated_us = now_us;
        const uint32_t mask = mask_shared();
        const Gimbal::Sample sample = latest_sample;
        const Gimbal::Output result = output;
        unmask_shared(mask);
        // How the camera is mounted is not known yet, so no pose goes to the camera.
        Gimbal::Protocol::Status status =
            reporter.report(now_us, sample, nullptr, result, Gimbal::Protocol::Mounting::UNKNOWN);
        status.health = reported_health();
        link->update(now_us, status);
    }
    for (Port port : {PORT_EXTERNAL, PORT_CAMERA}) {
        size_t room = uart_space(port);
        room = room < sizeof(data) ? room : sizeof(data);
        const size_t count =
            port == PORT_CAMERA ? link->pull_camera(data, room, now_us) : link->pull_external(data, room, now_us);
        if (count != 0) {
            uart_write(port, data, count);
        }
    }
}

// Travel for yaw and pitch is from [angle.limits_normal]. Roll travel, safe voltage, speed,
// acceleration, protection thresholds and gains are unknown and stay zero. The controller
// rejects such a profile, so its output stays inhibited until someone measures them.
Gimbal::Profile board_profile()
{
    Gimbal::Profile p{};
    p.name = "siyi_a8";
    p.revision = 1;
    p.period_us = 1000;
    p.period_min_us = 500;
    p.period_max_us = 1500;
    p.sample_age_max_us = 2000;
    p.command_lifetime_max_us = 1000000;
    p.lease_us = 1000000;
    for (Gimbal::Axis_Profile &axis : p.axis) {
        axis.present = true;
        axis.drive = Gimbal::Drive_Kind::VOLTAGE;
        axis.inputs = Gimbal::INPUT_ANGLE | Gimbal::INPUT_RATE;
    }
    p.axis[Gimbal::PITCH].min_rad = -90.0f * RAD_PER_DEG;
    p.axis[Gimbal::PITCH].max_rad = 25.0f * RAD_PER_DEG;
    p.axis[Gimbal::YAW].min_rad = -135.0f * RAD_PER_DEG;
    p.axis[Gimbal::YAW].max_rad = 135.0f * RAD_PER_DEG;
    return p;
}

}  // namespace

void integration_init(const Calibration &calibration)
{
    joints = calibration;
    config_error = controller.init(board_profile(), Gimbal::Gain_Set{});

    make_build_text();
    Gimbal::Protocol::Config config;
    config.accept_motion = false;  // the demand ends in integration_tick()
    config.firmware_version = FIRMWARE_VERSION;
    config.build_id = build_text;
    // Differs from the start before it: the guard counts starts and the top half is the build.
    config.boot_id = static_cast<uint32_t>(_build_id[0]) << 24 | static_cast<uint32_t>(_build_id[1]) << 16 |
                     (boot_guard_counts().recorded & 0xFFFF);
    link = new (link_memory) Gimbal::Protocol::Link(config);
}

void integration_tick(uint64_t now_us, const Sensor_Frame &frame)
{
    struct Joint {
        Encoder encoder;
        float sign;  // [angle.sign]
    };
    constexpr Joint MAP[Gimbal::AXIS_COUNT] = {
        {ENCODER_ROLL, -1.0f}, {ENCODER_PITCH, 1.0f}, {ENCODER_YAW, 1.0f}};

    Gimbal::Sample sample{};
    sample.time_us = frame.time_us;
    const float dt_s = static_cast<float>(frame.time_us - last_time_us) * 1e-6f;
    for (uint8_t axis = 0; axis < Gimbal::AXIS_COUNT; axis++) {
        const Joint &joint = MAP[axis];
        float counts = static_cast<float>(frame.encoder_raw[joint.encoder]) -
                       joints.joint[joint.encoder].zero_counts;
        counts = counts < -2048.0f ? counts + 4096.0f : counts >= 2048.0f ? counts - 4096.0f : counts;
        const float angle = counts * RAD_PER_COUNT * joint.sign;
        sample.angle_rad[axis] = angle;
        if (last_time_us != 0 && dt_s > 0.0f) {
            sample.rate_rads[axis] = (angle - last_angle[axis]) / dt_s;
            if (joints.joint[joint.encoder].valid) {
                sample.calibrated_axes |= Gimbal::axis_bit(axis);
            }
            if (frame.encoder_valid[joint.encoder] && joints.joint[joint.encoder].valid) {
                sample.valid_axes |= Gimbal::axis_bit(axis);
            }
        }
        last_angle[axis] = angle;
    }
    last_time_us = frame.time_us;
    controller.step(now_us, sample, nullptr, output);
    latest_sample = sample;
    // The demand ends here. Connecting it to motor_tick() needs the bench facts that
    // motor.cpp lists as permits, and a profile that the controller accepts.
}

Controller_Status integration_status()
{
    return {static_cast<uint8_t>(output.state), static_cast<uint8_t>(config_error), output.fault_bits};
}

uint32_t link_frames(Port port)
{
    return link == nullptr ? 0 : (port == PORT_CAMERA ? link->camera_rx() : link->external_rx()).frames;
}

#else

Controller_Status integration_status()
{
    return {0xFF, 0, 0};
}

uint32_t link_frames(Port)
{
    return 0;
}

// Received bytes are discarded.
void link_service(uint64_t)
{
    uint8_t unused[64];
    for (uint8_t port = 0; port < PORT_COUNT; port++) {
        uart_read(static_cast<Port>(port), unused, sizeof(unused));
    }
}

void integration_init(const Calibration &)
{
}

void integration_tick(uint64_t, const Sensor_Frame &)
{
}

#endif

Loader_Refusal request_loader(Request_Link link)
{
    if (link != Request_Link::USB) {
        return Loader_Refusal::LINK;
    }
    if (motor_active()) {
        return Loader_Refusal::MOTORS_ACTIVE;
    }
    heater_output_kill();
    enter_loader();
    return Loader_Refusal::FLASH;
}

namespace {
uint64_t usb_reported_us;
bool host_served;
}

void usb_entry_report(uint64_t now_us)
{
    usb_reported_us = now_us;
}

bool usb_entry_alive()
{
    return usb_reported_us != 0 && time_us() - usb_reported_us < 100000;
}

void usb_host_report()
{
    host_served = true;
}

bool usb_host_served()
{
    return host_served;
}

void integration_poll(uint64_t now_us)
{
    link_service(now_us);
#if SIYI_A8_USB_LOADER_ENTRY
    usb_loader_entry(now_us);
#endif
}

#if SIYI_A8_TEST_UPDATE_ENTRY

extern "C" {
volatile uint32_t test_update_request;  // 1 + Request_Link
volatile uint32_t test_update_answer;   // 1 + Loader_Refusal
volatile uint32_t test_usb_fault;       // not zero: the device is not initialized or not serviced
volatile uint32_t test_usb_no_host;     // not zero: no host ever gets a reply

void usb_loader_entry(uint64_t now_us)
{
    if (test_usb_fault != 0) {
        return;
    }
    usb_entry_report(now_us);
    if (test_usb_no_host == 0) {
        usb_host_report();
    }
    const uint32_t request = test_update_request;
    if (request != 0) {
        test_update_request = 0;
        test_update_answer =
            1 + static_cast<uint32_t>(request_loader(static_cast<Request_Link>(request - 1)));
    }
}
}

#endif

}  // namespace Siyi_A8
