// Simulation-only exchange with the host plant. Mirrored in sim/renode/plant.py.
// Each record ends in its commit word, written last with the tick number.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Mailbox {

constexpr uint32_t REQUEST = 0x60000000;
constexpr uint32_t RESPONSE = 0x60001000;  // the only torque output of this image
constexpr uint32_t SCHEMA = 1;

enum Event : uint32_t { ARM = 1, DISARM = 2, CLEAR_FAULT = 4 };  // applied in this order before the step

struct Request {
    uint32_t schema, epoch, tick, events;
    uint64_t now_us, sample_us;
    float angle_rad[3], rate_rads[3];
    uint32_t valid_axes, drive_fault_axes;
    uint32_t has_command, source, mode, frame, axes, takeover;
    uint64_t receipt_us, expiry_us;
    float target_rad[3], target_rads[3];
    uint32_t reserved, commit;
};
static_assert(sizeof(Request) == 136 && offsetof(Request, commit) == 132);

struct Response {
    uint32_t schema, epoch, tick, enabled_axes;
    uint64_t now_us, fault_time_us;
    uint32_t kind[3];
    float demand[3];  // N m, rad/s, rad or V as chosen by kind
    uint32_t fault_bits, primary_fault, state, stop_reason, command_result, lease_source, saturated_axes;
    uint32_t unproven_axes;
    float setpoint_rad[3], setpoint_rads[3];
    uint64_t drive_fault_time_us;
    uint8_t degraded_reason[3], degraded_axes, uncalibrated_axes, probing, reserved[2];
    uint32_t reserved2, commit;
};
static_assert(sizeof(Response) == 136 && offsetof(Response, drive_fault_time_us) == 112 && offsetof(Response, commit) == 132);

}  // namespace Mailbox
