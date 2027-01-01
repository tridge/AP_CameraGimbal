// Records exchanged with the protocol layer. Angles are joint angles in the camera
// application's canonical signs: pitch up, yaw right and roll right are positive,
// in either mounting orientation.
#pragma once

#include <stdint.h>

#include "apcam/gimbal_mcu_link.h"

namespace Gimbal {
namespace Protocol {

constexpr uint8_t ROLL_AXIS = 0;
constexpr uint8_t PITCH_AXIS = 1;
constexpr uint8_t YAW_AXIS = 2;
constexpr uint8_t AXES = 3;
constexpr uint8_t POINTING_AXES = (1U << PITCH_AXIS) | (1U << YAW_AXIS);
constexpr uint8_t ALL_AXES_MASK = (1U << AXES) - 1U;

enum class Link_Source : uint8_t { CAMERA, VEHICLE };
constexpr uint8_t LINK_SOURCE_COUNT = 2;

enum class Motion : uint8_t { KEEP_ALIVE, HOLD, ANGLE, RATE, CENTER };

// A request exactly as received. This layer checks its form only. Arming, ownership,
// travel and speed limits belong to the controller.
struct Motion_Command {
    uint64_t receipt_us;
    uint64_t expiry_us;
    float angle_rad[AXES];
    float rate_rads[AXES];
    Link_Source source;
    Motion motion;
    uint8_t axes;
    uint8_t earth_axes;  // axes whose target is fixed to the horizon or north
    bool takeover;       // may end another source's control, see Link::submit()
};

// Vehicle attitude as last received, for the stabiliser. Newest by receipt time.
struct Vehicle_Attitude {
    uint64_t receipt_us;
    float quaternion_wxyz[4];
    bool valid;
};

enum class Mounting : uint8_t { UNKNOWN = 0, UPRIGHT = 1, INVERTED = 2 };  // 6B/17 values

// Supplied by the caller. Nothing is reported from a pose that is invalid or old.
struct Status {
    uint64_t pose_us;
    float angle_rad[AXES];
    float rate_rads[AXES];
    bool pose_valid;
    bool faulted;
    Mounting mounting;
    uint8_t earth_axes;              // axes whose angle is from the horizon, not the vehicle
    uint8_t motion_mode;             // 0 lock, 1 follow, 2 FPV
    uint32_t mavlink_failure_flags;  // GIMBAL_DEVICE_ERROR_FLAGS
    uint32_t fault_bits;             // the controller's own codes, sent as HEARTBEAT.custom_mode
    // The rest is for 6B/60 and 6B/64, with the values defined in apcam/gimbal_mcu_link.h.
    uint8_t state;
    uint8_t mode;
    uint8_t owner;
    uint8_t health;
    bool motors_latched;             // off until the power is cycled, and all motion is refused
    bool horizon_degraded;           // pose is usable, but roll and pitch may be off
    uint8_t refusal;
    uint8_t degraded_axes;
    uint8_t stop_reason;
    uint8_t link_health[APCAM_GMCU_LINKS];
    uint8_t uncalibrated_axes;
};

// Settings that the camera can list, read and write. Calls are made while receiving, in
// the context of the protocol layer, and the port stores a value before it returns.
class Settings_Port {
public:
    virtual uint8_t count() const = 0;
    virtual bool read(uint8_t index, apcam_gmcu_param &out) const = 0;
    virtual apcam_gmcu_result write(uint8_t index, float value) = 0;
    virtual bool failed() const = 0;  // stored settings could not be used or saved

protected:
    ~Settings_Port() = default;
};

struct Config {
    // Rates must be repeated. An angle request has to last for the whole move.
    uint32_t rate_lifetime_us = 500000;
    uint32_t angle_lifetime_us = 5000000;
    uint32_t keep_alive_lifetime_us = 1000000;
    uint32_t vehicle_hold_us = 5000000;  // control stays with the vehicle this long after its last request
    uint32_t listen_us = 3000000;        // wait for other autopilots before taking a system ID
    uint32_t pose_max_age_us = 100000;
    uint32_t camera_gap_us = 20000;     // pause that ends an unfinished private frame
    uint32_t external_gap_us = 50000;
    uint32_t reassembly_us = 250000;    // pause allowed between fragments from the camera
    uint32_t tx_max_age_us = 1000000;
    uint32_t camera_bytes_per_s = 23040;
    uint32_t external_bytes_per_s = 11520;

    uint8_t system_id = 0;  // the vehicle's. 0 learns it, and is silent before
    uint8_t component_id = 154;
    // With stabilised set, roll and pitch are always relative to the horizon. MAVLink calls
    // that the default of a stabilising gimbal, and ArduPilot relies on it: it sends no lock
    // flags when only yaw follows the vehicle. Joint roll and pitch are then not offered.
    bool stabilised = false;
    uint16_t capability_flags = 0x036E;  // neutral, three axes, vehicle-relative only
    uint32_t firmware_version = 0;       // gimbal part of the SDK version reply, 0 if unknown
    uint32_t hardware_version = 0;
    uint64_t uid = 0;
    bool camera_must_answer = false;     // no motion before the camera has answered 6B/64
    bool accept_motion = true;           // false drops motion requests and denies them where a reply exists
    uint32_t boot_id = 0;                // must differ after every reset
    const char *build_id = "";           // up to 24 characters, sent in 6B/60
    const char *vendor_name = "SIYI";
    const char *model_name = "A8 mini";
    const char *siyi_hardware_id = "73";  // up to 12 characters. 73 is the A8 mini, the rest would be a serial number
    float angle_min_rad[AXES] = {-0.52359878f, -1.57079633f, -2.35619449f};
    float angle_max_rad[AXES] = {0.52359878f, 0.43633231f, 2.35619449f};
};

// Every counter stops at its maximum.
struct Link_Counters {
    uint32_t misaddressed;
    uint32_t malformed;    // valid checksum, unusable contents
    uint32_t unsupported;  // understood but not implemented here
    uint32_t duplicates;   // repeated deliveries that were not executed again
    uint32_t delegated;
    uint32_t forwarded;
    uint32_t returned;     // camera packets sent to the external link
    uint32_t commands;
    uint32_t refused;      // motion requests that Link::motion_allowed() turned down
    uint32_t superseded;   // replaced by a newer command before being taken
    uint32_t expired;
};

}  // namespace Protocol
}  // namespace Gimbal
