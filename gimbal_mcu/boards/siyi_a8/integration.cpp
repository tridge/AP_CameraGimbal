// The only file that knows the portable controller and the protocols. Both are built on
// other branches. Until gimbal_mcu/core is present the board runs its drivers alone.
#include "board.h"
#include "boot_guard.h"
#include "registers.h"

#if __has_include("core/controller.h")
#define HAVE_CONTROLLER 1
#include "core/controller.h"
#include "hal/hal.h"
#else
#define HAVE_CONTROLLER 0
#endif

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
    // The demand ends here. Connecting it to motor_tick() needs the bench facts that
    // motor.cpp lists as permits, and a profile that the controller accepts.
}

Controller_Status integration_status()
{
    return {static_cast<uint8_t>(output.state), static_cast<uint8_t>(config_error), output.fault_bits};
}

#else

Controller_Status integration_status()
{
    return {0xFF, 0, 0};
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
}

void usb_entry_report(uint64_t now_us)
{
    usb_reported_us = now_us;
}

bool usb_entry_alive()
{
    return usb_reported_us != 0 && time_us() - usb_reported_us < 100000;
}

// No serial protocol is linked yet. Received bytes are discarded.
void integration_poll(uint64_t now_us)
{
    uint8_t unused[64];
    for (uint8_t port = 0; port < PORT_COUNT; port++) {
        uart_read(static_cast<Port>(port), unused, sizeof(unused));
    }
#if SIYI_A8_USB_LOADER_ENTRY
    usb_loader_entry(now_us);
#else
    (void)now_us;
#endif
}

#if SIYI_A8_TEST_UPDATE_ENTRY

extern "C" {
volatile uint32_t test_update_request;  // 1 + Request_Link
volatile uint32_t test_update_answer;   // 1 + Loader_Refusal
volatile uint32_t test_usb_fault;       // not zero: the device is not initialized or not serviced

void usb_loader_entry(uint64_t now_us)
{
    if (test_usb_fault != 0) {
        return;
    }
    usb_entry_report(now_us);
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
