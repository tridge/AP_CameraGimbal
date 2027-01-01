// Driver interfaces. Each instance pairs its own context with a typed operations table.
// Every call is bounded and nonblocking. Board code owns buses, interrupts and DMA.
#pragma once

#include "../core/types.h"

namespace Gimbal {

enum class Status : uint8_t { OK, NOT_READY, BUSY, FAILED, UNSUPPORTED, READ_ONLY };

struct Clock_Ops {
    uint64_t (*now_us)(void *context);  // monotonic, already extended to 64 bits
    Status (*schedule_tick)(void *context, uint64_t deadline_us);
};

struct Imu_Sample {
    uint64_t time_us;
    float gyro_body_rads[3];
    float accel_body_mss[3];
    float temperature_degc;
    bool gyro_valid;
    bool accel_valid;
    bool temperature_valid;
};

struct Imu_Ops {
    Status (*init)(void *context);
    Status (*identify)(void *context, uint32_t &device_id);
    Status (*fetch)(void *context, Imu_Sample &sample);
    Status (*health)(void *context);
};

struct Joint_Sample {
    uint64_t time_us;
    float angle_rad;
    float rate_rads;
    uint32_t calibration_revision;
    bool valid;
    bool continuous;
};

struct Joint_Ops {
    Status (*fetch)(void *context, Joint_Sample &sample);
};

struct Actuator_Limits {
    Drive_Kind kind;
    float demand_min;  // unit follows kind
    float demand_max;
};

struct Actuator_Ops {
    Actuator_Limits (*describe)(void *context);
    Status (*inhibit)(void *context);
    Status (*enable)(void *context);
    Status (*apply)(void *context, const Axis_Output &demand);
    Status (*fault)(void *context, uint64_t &time_us);  // OK when healthy
};

struct Transport_Status {
    uint32_t receive_overflows;
    uint32_t transmit_overflows;
    bool connected;
};

struct Transport_Ops {
    size_t (*receive)(void *context, uint8_t *data, size_t capacity);
    size_t (*transmit)(void *context, const uint8_t *data, size_t length);
    Transport_Status (*status)(void *context);
};

// A read-only implementation returns Status::READ_ONLY from stage, commit and restore.
struct Storage_Ops {
    Status (*read)(void *context, uint32_t &version, uint8_t *data, size_t length);
    Status (*stage)(void *context, uint32_t version, const uint8_t *data, size_t length);
    Status (*verify)(void *context);
    Status (*commit)(void *context);
    Status (*restore)(void *context);
};

template <typename Ops> struct Driver {
    void *context;
    const Ops *ops;
};

using Clock = Driver<Clock_Ops>;
using Imu = Driver<Imu_Ops>;
using Joint_Feedback = Driver<Joint_Ops>;
using Actuator = Driver<Actuator_Ops>;
using Transport = Driver<Transport_Ops>;
using Storage = Driver<Storage_Ops>;

}  // namespace Gimbal
