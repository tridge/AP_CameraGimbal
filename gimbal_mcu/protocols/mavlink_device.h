// Gimbal Protocol v2 device messages. Encoding only: no state, queues or addressing.
#pragma once

#include "frames.h"
#include "types.h"

namespace Gimbal {
namespace Protocol {

namespace Mavlink_Id {
constexpr uint32_t HEARTBEAT = 0;
constexpr uint32_t ATTITUDE = 30;
constexpr uint32_t COMMAND_INT = 75;
constexpr uint32_t COMMAND_LONG = 76;
constexpr uint32_t COMMAND_ACK = 77;
constexpr uint32_t GIMBAL_DEVICE_INFORMATION = 283;
constexpr uint32_t GIMBAL_DEVICE_SET_ATTITUDE = 284;
constexpr uint32_t GIMBAL_DEVICE_ATTITUDE_STATUS = 285;
constexpr uint32_t AUTOPILOT_STATE_FOR_GIMBAL_DEVICE = 286;
}  // namespace Mavlink_Id

// MAV_RESULT values.
enum class Mav_Result : uint8_t {
    ACCEPTED = 0,
    TEMPORARILY_REJECTED = 1,
    DENIED = 2,
    UNSUPPORTED = 3,
    COMMAND_LONG_ONLY = 7,
};

// Copies a payload, restoring zeros that MAVLink 2 dropped. A short MAVLink 1 payload
// is malformed.
bool expand_payload(const Mavlink_View &view, uint8_t *out, size_t size);

// Capabilities of a stabilised gimbal: horizon roll and pitch, yaw that follows or locks.
constexpr uint16_t STABILISED_CAPABILITIES = 0x17B6;

// From roll, pitch and yaw in radians at payload + 4, as in ATTITUDE and SIYI 22.
bool attitude_from_euler(const uint8_t *payload, float q[4]);
constexpr size_t EULER_ATTITUDE_SIZE = 28;
constexpr size_t AUTOPILOT_STATE_SIZE = 53;

constexpr size_t SET_ATTITUDE_SIZE = 32;

// Fills motion, axes, earth_axes and targets. False for contents that are malformed or
// that ask for something contradictory. Retract wins over neutral, and both win over
// every other field, so those are not examined. There is no retracted position on
// the A8, so both mean centre. Rates are applied as joint rates.
bool decode_set_attitude(const uint8_t payload[SET_ATTITUDE_SIZE], Motion_Command &command);

constexpr size_t HEARTBEAT_SIZE = 9;
constexpr size_t COMMAND_ACK_SIZE = 10;
constexpr size_t DEVICE_INFORMATION_SIZE = 145;
constexpr size_t ATTITUDE_STATUS_SIZE = 49;

// custom_mode carries the exact fault bits. The attitude status has only broad flags, and
// it stops when a fault makes the pose unusable. The heartbeat does not.
void encode_heartbeat(uint8_t out[HEARTBEAT_SIZE], const Status &status);
void encode_ack(uint8_t out[COMMAND_ACK_SIZE], uint16_t command, Mav_Result result, uint8_t system,
                uint8_t component);
void encode_information(uint8_t out[DEVICE_INFORMATION_SIZE], const Config &config, uint32_t time_ms);
void encode_attitude_status(uint8_t out[ATTITUDE_STATUS_SIZE], const Status &status, uint32_t time_ms);

}  // namespace Protocol
}  // namespace Gimbal
