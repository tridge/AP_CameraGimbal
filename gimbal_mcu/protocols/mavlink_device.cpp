#include "mavlink_device.h"

#include <math.h>
#include <string.h>

namespace Gimbal {
namespace Protocol {
namespace {

// GIMBAL_DEVICE_FLAGS
constexpr uint16_t FLAG_RETRACT = 1;
constexpr uint16_t FLAG_NEUTRAL = 2;
constexpr uint16_t FLAG_ROLL_LOCK = 4;
constexpr uint16_t FLAG_PITCH_LOCK = 8;
constexpr uint16_t FLAG_YAW_LOCK = 16;
constexpr uint16_t FLAG_YAW_IN_VEHICLE_FRAME = 32;
constexpr uint16_t FLAG_YAW_IN_EARTH_FRAME = 64;

void put_text(uint8_t *out, const char *text, size_t size)
{
    for (size_t i = 0; i < size && text && text[i]; i++) {
        out[i] = static_cast<uint8_t>(text[i]);
    }
}

// Splits q in the order of the joints: yaw, then roll, then pitch. With zero roll these are
// the usual Euler angles, and looking straight down is an ordinary direction. False unless q
// is close to unit length.
bool angles_from_quaternion(const float q_in[4], float angle_rad[AXES])
{
    float squared = 0.0f;
    for (uint8_t i = 0; i < 4; i++) {
        squared += q_in[i] * q_in[i];
    }
    if (!(squared > 0.9f && squared < 1.1f)) {
        return false;
    }
    const float scale = 1.0f / sqrtf(squared);
    const float w = q_in[0] * scale;
    const float x = q_in[1] * scale;
    const float y = q_in[2] * scale;
    const float z = q_in[3] * scale;
    float sine = 2.0f * (w * x + y * z);
    sine = sine > 1.0f ? 1.0f : sine < -1.0f ? -1.0f : sine;
    angle_rad[ROLL_AXIS] = asinf(sine);
    angle_rad[PITCH_AXIS] = atan2f(2.0f * (w * y - x * z), 1.0f - 2.0f * (x * x + y * y));
    angle_rad[YAW_AXIS] = atan2f(2.0f * (w * z - x * y), 1.0f - 2.0f * (x * x + z * z));
    return true;
}

}  // namespace

bool expand_payload(const Mavlink_View &view, uint8_t *out, size_t size)
{
    if (view.version == 1 && view.size < size) {
        return false;
    }
    const size_t copied = view.size < size ? view.size : size;
    memcpy(out, view.payload, copied);
    memset(out + copied, 0, size - copied);
    return true;
}

bool attitude_from_euler(const uint8_t *payload, float q[4])
{
    float c[3], s[3];
    for (uint8_t i = 0; i < 3; i++) {
        const float angle = get_float(payload + 4 + 4 * i);
        if (!(fabsf(angle) < 7.0f)) {
            return false;
        }
        c[i] = cosf(angle / 2);
        s[i] = sinf(angle / 2);
    }
    q[0] = c[0] * c[1] * c[2] + s[0] * s[1] * s[2];
    q[1] = s[0] * c[1] * c[2] - c[0] * s[1] * s[2];
    q[2] = c[0] * s[1] * c[2] + s[0] * c[1] * s[2];
    q[3] = c[0] * c[1] * s[2] - s[0] * s[1] * c[2];
    return true;
}

bool decode_set_attitude(const uint8_t payload[SET_ATTITUDE_SIZE], Motion_Command &command)
{
    const uint16_t flags = get_u16(payload + 28);
    command.axes = ALL_AXES_MASK;
    command.earth_axes = 0;
    if (flags & (FLAG_RETRACT | FLAG_NEUTRAL)) {
        command.motion = Motion::CENTER;
        return true;
    }
    if ((flags & FLAG_YAW_IN_VEHICLE_FRAME) && (flags & FLAG_YAW_IN_EARTH_FRAME)) {
        return false;
    }
    if (flags & FLAG_ROLL_LOCK) {
        command.earth_axes |= 1U << ROLL_AXIS;
    }
    if (flags & FLAG_PITCH_LOCK) {
        command.earth_axes |= 1U << PITCH_AXIS;
    }
    if (flags & (FLAG_YAW_LOCK | FLAG_YAW_IN_EARTH_FRAME)) {
        command.earth_axes |= 1U << YAW_AXIS;
    }

    float q[4];
    uint8_t ignored = 0;
    for (uint8_t i = 0; i < 4; i++) {
        q[i] = get_float(payload + 4 * i);
        if (isnan(q[i])) {
            ignored++;
        }
    }
    uint8_t rate_axes = 0;
    bool moving = false;
    for (uint8_t i = 0; i < AXES; i++) {
        const float rate = get_float(payload + 16 + 4 * i);
        if (isinf(rate)) {
            return false;
        }
        if (!isnan(rate)) {
            rate_axes |= static_cast<uint8_t>(1U << i);
            command.rate_rads[i] = rate;
            moving = moving || rate != 0.0f;
        }
    }
    if (ignored == 0) {
        // Rates alongside an attitude would be feed-forward, which is not supported.
        command.motion = Motion::ANGLE;
        return !moving && angles_from_quaternion(q, command.angle_rad);
    }
    if (ignored != 4 || rate_axes == 0) {
        return false;
    }
    command.axes = rate_axes;
    command.earth_axes &= rate_axes;
    command.motion = moving ? Motion::RATE : Motion::HOLD;
    return true;
}

void encode_heartbeat(uint8_t out[HEARTBEAT_SIZE], const Status &status)
{
    memset(out, 0, HEARTBEAT_SIZE);
    put_u32(out, status.fault_bits);
    out[4] = 26;                // MAV_TYPE_GIMBAL
    out[5] = 8;                 // MAV_AUTOPILOT_INVALID
    out[7] = status.faulted || status.horizon_degraded ? 5 : 4;  // MAV_STATE_CRITICAL or ACTIVE
    out[8] = 3;
}

void encode_ack(uint8_t out[COMMAND_ACK_SIZE], uint16_t command, Mav_Result result, uint8_t system,
                uint8_t component)
{
    memset(out, 0, COMMAND_ACK_SIZE);
    put_u16(out, command);
    out[2] = static_cast<uint8_t>(result);
    out[8] = system;
    out[9] = component;
}

void encode_information(uint8_t out[DEVICE_INFORMATION_SIZE], const Config &config, uint32_t time_ms)
{
    memset(out, 0, DEVICE_INFORMATION_SIZE);
    put_u32(out, static_cast<uint32_t>(config.uid));
    put_u32(out + 4, static_cast<uint32_t>(config.uid >> 32));
    put_u32(out + 8, time_ms);
    put_u32(out + 12, config.firmware_version);
    put_u32(out + 16, config.hardware_version);
    for (uint8_t i = 0; i < AXES; i++) {
        put_float(out + 20 + 8 * i, config.angle_min_rad[i]);
        put_float(out + 24 + 8 * i, config.angle_max_rad[i]);
    }
    put_u16(out + 44, config.stabilised ? STABILISED_CAPABILITIES : config.capability_flags);
    put_text(out + 48, config.vendor_name, 32);
    put_text(out + 80, config.model_name, 32);
}

void encode_attitude_status(uint8_t out[ATTITUDE_STATUS_SIZE], const Status &status, uint32_t time_ms)
{
    memset(out, 0, ATTITUDE_STATUS_SIZE);
    const float cr = cosf(status.angle_rad[ROLL_AXIS] / 2);
    const float sr = sinf(status.angle_rad[ROLL_AXIS] / 2);
    const float cp = cosf(status.angle_rad[PITCH_AXIS] / 2);
    const float sp = sinf(status.angle_rad[PITCH_AXIS] / 2);
    const float cy = cosf(status.angle_rad[YAW_AXIS] / 2);
    const float sy = sinf(status.angle_rad[YAW_AXIS] / 2);
    put_u32(out, time_ms);
    put_float(out + 4, cy * cr * cp - sy * sr * sp);  // yaw, roll, pitch: the joints' order
    put_float(out + 8, cy * sr * cp - sy * cr * sp);
    put_float(out + 12, cy * cr * sp + sy * sr * cp);
    put_float(out + 16, sy * cr * cp + cy * sr * sp);
    for (uint8_t i = 0; i < AXES; i++) {
        put_float(out + 20 + 4 * i, status.rate_rads[i]);
    }
    constexpr uint32_t MOTOR_ERROR = 32;  // requests have no answer of their own, so a refusal shows here
    put_u32(out + 32, status.mavlink_failure_flags | (status.motors_latched ? MOTOR_ERROR : 0));
    const bool level = (status.earth_axes & (1U << PITCH_AXIS)) != 0;
    put_u16(out + 36, static_cast<uint16_t>(FLAG_YAW_IN_VEHICLE_FRAME | (level ? FLAG_ROLL_LOCK | FLAG_PITCH_LOCK : 0) |
                                            (level && status.motion_mode == 0 ? FLAG_YAW_LOCK : 0)));
    put_float(out + 40, NAN);  // yaw relative to north is unknown
    put_float(out + 44, NAN);
}

}  // namespace Protocol
}  // namespace Gimbal
