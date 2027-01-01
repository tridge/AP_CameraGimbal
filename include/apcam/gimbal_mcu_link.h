#ifndef APCAM_GIMBAL_MCU_LINK_H
#define APCAM_GIMBAL_MCU_LINK_H
/*
 * Additions to the SIYI v2 private UART link, used only by replacement gimbal
 * MCU firmware. This is the one definition of these messages. The MCU protocol
 * adapter, camera app and SITL (sitl/gimbal_mcu_sim.py) follow it.
 *
 * All use link 6B. Integers and floats are little endian, text is NUL padded.
 *
 * 60 STATUS, MCU -> Linux, flags 08. Sent at 5 Hz from boot without being
 *    asked. Stock firmware never sends it, and Linux sends 61 and 62 only while
 *    STATUS is fresh, so a stock MCU never receives an unknown command.
 *      u8  layout          1. Other layouts are ignored.
 *      u8  state           0 boot, 1 checks, 2 ready, 3 active, 4 fault, 5 update_pending
 *      u8  mode            0 hold, 1 angle, 2 rate, 3 recenter, 255 none
 *      u8  owner           0 none, 1 camera, 2 vehicle, 3 web, 4 diagnostic
 *      u8  health          0 unknown, 1 ok, 2 degraded, 3 failed
 *      u8  param_count
 *      u8  stop_reason     why motion last stopped: 0 never or unknown, 1 disarmed,
 *                          2 no sender, 3 fault, 4 update
 *      u8  flags           bit 0 a camera motion request would be given control
 *                          bit 1 DISARM (63) is understood
 *                          bit 2 the settings in use are not all in storage
 *                          bit 3 an axis yields to an outside force with less drive
 *                          bits 4-7 why a motion command was refused within the last second,
 *                          in the order of Gimbal::Command_Result there. 0 none
 *      Both were sent as 0 by the first firmware and ignored by the first readers.
 *      u32 faults          bits in the order of Gimbal::Fault in gimbal_mcu/core/types.h
 *      u32 boot_id         differs after every MCU reset
 *      u32 uptime_ms
 *      char version[24]    running firmware
 *    These 44 bytes never change: older Linux builds refuse any other length. New
 *    fields go into 64.
 *
 * 61 PARAM_READ, Linux -> MCU, flags 09. Reads the stored value.
 *      u8 index (255: look up by name), char name[16]
 *    Reply, flags 0A:
 *      u8 index (as requested), char name[16], u8 type (0 float, 1 integer, 255 no such
 *      parameter), u8 access (0 read only, 1 writable), f32 value, f32 min, f32 max,
 *      f32 default, char unit[8]
 *
 * 62 PARAM_WRITE, Linux -> MCU, flags 09.
 *      u32 request, char name[16], f32 value
 *    Reply, flags 0A:
 *      u32 request, char name[16], u8 result, f32 value now stored
 *    result: 0 stored, 1 no such parameter, 2 out of range, 3 busy (refused while
 *    motion is active), 4 storage failed, 5 read only.
 *    The MCU validates and stores the value before it replies. A failure keeps the
 *    previous value. It must not write storage when the value is already stored.
 *    "Stored" is only answered when storage holds the value. A request with the number,
 *    name and value of the last stored one repeats its reply. Any other is a new request,
 *    so a refused write can be tried again and a restarted sender may reuse numbers.
 *    Linux numbers these itself. The number in the web request is a separate one.
 *    A write never arms, moves or releases a drive.
 *
 * 63 DISARM, Linux -> MCU, flags 09. Releases the motors, whoever is in control. They stay
 *    off until the power is switched off and on, also after a reset.
 *      u32 request, u32 boot_id (from STATUS)
 *    Reply, flags 0A, once the motors are off:
 *      u32 request, u32 boot_id (the MCU's own), u8 result
 *    result: 0 motors off, 1 other boot_id and nothing done.
 *    Repeating it is harmless. Only sent while STATUS has flag bit 1.
 *
 * 64 HEALTH, MCU -> Linux, flags 08, with each STATUS. Linux builds that do not know it
 *    ignore it.
 *      u8  layout          1. Other layouts are ignored.
 *      u8  link_health[4]  external serial, camera serial, ADC, USB. Values as health,
 *                          0 if not fitted.
 *      u8  uncalibrated    bit per axis (0 roll, 1 pitch, 2 yaw) without a usable stored
 *                          calibration. Such an axis keeps the state at checks.
 *      u8  flags           bit 0 roll and pitch are usable but may be off, because gravity
 *                          could not be trusted for a while. Health is then degraded too.
 *                          bit 1 motors off after a DISARM. They stay off until the power is
 *                          switched off and on, and all motion is refused from every link.
 *                          The state still says ready, so show this in its place.
 *      u32 boot_id         as in STATUS
 *    Linux answers each with 64, flags 09:
 *      u32 boot_id         from the message
 *    An MCU that can drive motors refuses all motion, from every link, until the first
 *    answer with its own boot_id. So a camera too old to show or stop what the MCU does
 *    never sees it move. Later silence changes nothing until the MCU restarts.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum apcam_gmcu_command : uint8_t {
    APCAM_GMCU_STATUS = 0x60,
    APCAM_GMCU_PARAM_READ = 0x61,
    APCAM_GMCU_PARAM_WRITE = 0x62,
    APCAM_GMCU_DISARM = 0x63,
    APCAM_GMCU_HEALTH = 0x64,
};
enum apcam_gmcu_flag : uint8_t {
    APCAM_GMCU_CONTROL_FREE = 1, APCAM_GMCU_HAS_DISARM = 2, APCAM_GMCU_UNSAVED = 4, APCAM_GMCU_REDUCED = 8,
    APCAM_GMCU_REFUSAL_SHIFT = 4, APCAM_GMCU_REFUSAL_MASK = 15,
};
enum apcam_gmcu_state : uint8_t {
    APCAM_GMCU_BOOT, APCAM_GMCU_CHECKS, APCAM_GMCU_READY,
    APCAM_GMCU_ACTIVE, APCAM_GMCU_FAULT, APCAM_GMCU_UPDATE_PENDING,
};
enum apcam_gmcu_health : uint8_t {
    APCAM_GMCU_HEALTH_UNKNOWN, APCAM_GMCU_HEALTH_OK, APCAM_GMCU_HEALTH_DEGRADED, APCAM_GMCU_HEALTH_FAILED,
};
enum apcam_gmcu_link_index : uint8_t {
    APCAM_GMCU_LINK_EXTERNAL, APCAM_GMCU_LINK_CAMERA, APCAM_GMCU_LINK_ADC, APCAM_GMCU_LINK_USB,
};
enum apcam_gmcu_owner : uint8_t {
    APCAM_GMCU_OWNER_NONE, APCAM_GMCU_OWNER_CAMERA, APCAM_GMCU_OWNER_VEHICLE,
    APCAM_GMCU_OWNER_WEB, APCAM_GMCU_OWNER_DIAGNOSTIC,
};
enum apcam_gmcu_result : uint8_t {
    APCAM_GMCU_STORED, APCAM_GMCU_UNKNOWN, APCAM_GMCU_RANGE,
    APCAM_GMCU_BUSY, APCAM_GMCU_STORAGE, APCAM_GMCU_READ_ONLY,
};

#define APCAM_GMCU_LAYOUT 1U
#define APCAM_GMCU_BY_NAME 255U
#define APCAM_GMCU_NAME 16U
#define APCAM_GMCU_UNIT 8U
#define APCAM_GMCU_VERSION 24U
#define APCAM_GMCU_LINKS 4U
#define APCAM_GMCU_STATUS_SIZE 44U
#define APCAM_GMCU_HEALTH_SIZE 11U
#define APCAM_GMCU_HORIZON_DEGRADED 1U
#define APCAM_GMCU_MOTORS_LATCHED 2U
#define APCAM_GMCU_HEALTH_ANSWER_SIZE 4U
#define APCAM_GMCU_READ_SIZE 17U
#define APCAM_GMCU_READ_REPLY_SIZE 43U
#define APCAM_GMCU_WRITE_SIZE 24U
#define APCAM_GMCU_WRITE_REPLY_SIZE 25U
#define APCAM_GMCU_DISARM_SIZE 8U
#define APCAM_GMCU_DISARM_REPLY_SIZE 9U

struct apcam_gmcu_status {
    uint8_t state, mode, owner, health, param_count, stop_reason, flags;
    uint32_t faults, boot_id, uptime_ms;
    char version[APCAM_GMCU_VERSION + 1];
};
struct apcam_gmcu_health_report {
    uint8_t link_health[APCAM_GMCU_LINKS], uncalibrated, flags;
    uint32_t boot_id;
};
struct apcam_gmcu_param {
    uint8_t index, type, writable;
    char name[APCAM_GMCU_NAME + 1], unit[APCAM_GMCU_UNIT + 1];
    float value, minimum, maximum, default_value;
};

static inline uint32_t apcam_gmcu_get_u32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline void apcam_gmcu_put_u32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8U * i));
}
static inline float apcam_gmcu_get_float(const uint8_t *p)
{
    const uint32_t raw = apcam_gmcu_get_u32(p);
    float value;
    memcpy(&value, &raw, sizeof(value));
    return value;
}
static inline void apcam_gmcu_put_float(uint8_t *p, float value)
{
    uint32_t raw;
    memcpy(&raw, &value, sizeof(raw));
    apcam_gmcu_put_u32(p, raw);
}
/* Copy fixed-width text, replacing anything which is not printable ASCII. */
static inline void apcam_gmcu_get_text(char *out, const uint8_t *in, size_t width)
{
    size_t i = 0;
    for (; i < width && in[i]; i++) out[i] = in[i] >= 0x20 && in[i] < 0x7f ? (char)in[i] : '?';
    out[i] = '\0';
}
static inline bool apcam_gmcu_parse_status(const uint8_t *p, size_t length, apcam_gmcu_status *out)
{
    if (length != APCAM_GMCU_STATUS_SIZE || p[0] != APCAM_GMCU_LAYOUT) return false;
    out->state = p[1]; out->mode = p[2]; out->owner = p[3];
    out->health = p[4]; out->param_count = p[5];
    out->stop_reason = p[6]; out->flags = p[7];
    out->faults = apcam_gmcu_get_u32(p + 8);
    out->boot_id = apcam_gmcu_get_u32(p + 12);
    out->uptime_ms = apcam_gmcu_get_u32(p + 16);
    apcam_gmcu_get_text(out->version, p + 20, APCAM_GMCU_VERSION);
    return true;
}
static inline bool apcam_gmcu_parse_health(const uint8_t *p, size_t length, apcam_gmcu_health_report *out)
{
    if (length != APCAM_GMCU_HEALTH_SIZE || p[0] != APCAM_GMCU_LAYOUT) return false;
    memcpy(out->link_health, p + 1, APCAM_GMCU_LINKS);
    out->uncalibrated = p[5];
    out->flags = p[6];
    out->boot_id = apcam_gmcu_get_u32(p + 7);
    return true;
}
static inline bool apcam_gmcu_parse_param(const uint8_t *p, size_t length, apcam_gmcu_param *out)
{
    if (length != APCAM_GMCU_READ_REPLY_SIZE) return false;
    out->index = p[0];
    apcam_gmcu_get_text(out->name, p + 1, APCAM_GMCU_NAME);
    out->type = p[17]; out->writable = p[18];
    out->value = apcam_gmcu_get_float(p + 19);
    out->minimum = apcam_gmcu_get_float(p + 23);
    out->maximum = apcam_gmcu_get_float(p + 27);
    out->default_value = apcam_gmcu_get_float(p + 31);
    apcam_gmcu_get_text(out->unit, p + 35, APCAM_GMCU_UNIT);
    return true;
}

/* Loopback request from the web server to the camera app, on the manual control
 * socket. Parameter replies are sent once the MCU has answered. */
#define APCAM_GMCU_IPC_MAGIC UINT32_C(0x474d4331)
enum apcam_gmcu_ipc_action : uint32_t {
    APCAM_GMCU_IPC_STATUS = 1, APCAM_GMCU_IPC_READ, APCAM_GMCU_IPC_WRITE,
    APCAM_GMCU_IPC_DISARM,
};
enum apcam_camera_control : uint8_t {
    APCAM_CONTROL_NONE, APCAM_CONTROL_WEB, APCAM_CONTROL_SURVEY,
};
struct apcam_gmcu_ipc {
    uint32_t magic, action;
    int32_t result;          /* negative errno */
    uint32_t request;        /* client's number for a write */
    uint32_t status_age_ms, pose_age_ms; /* UINT32_MAX: never received */
    float roll, pitch, yaw;  /* radians */
    float value;             /* to write */
    uint8_t camera_control, unchanged, motors_latched;
    apcam_gmcu_status status;
    apcam_gmcu_param param;
};
#define APCAM_GMCU_FRESH_MS 1000U
#endif
