#ifndef APCAM_MANUAL_CONTROL_H
#define APCAM_MANUAL_CONTROL_H
#include "compiler.h"
#include <stdint.h>
/* Private loopback IPC shared by the web server and camera app. No persistent
 * state: a new app owns a new socket and issues new random lease tokens. */
#define APCAM_MANUAL_MAGIC UINT32_C(0x4d434131)
#define APCAM_MANUAL_LEASE_MS 5000U
#define APCAM_MANUAL_PULSE_MS 180U
enum apcam_manual_action {
    APCAM_MANUAL_ACQUIRE = 1,
    APCAM_MANUAL_RENEW,
    APCAM_MANUAL_RELEASE,
    APCAM_MANUAL_LEFT,
    APCAM_MANUAL_RIGHT,
    APCAM_MANUAL_UP,
    APCAM_MANUAL_DOWN,
    APCAM_MANUAL_CENTER,
    APCAM_MANUAL_ZOOM,
    APCAM_CAPTURE_PHOTO,
    APCAM_RECORD_START,
    APCAM_RECORD_STOP,
    APCAM_GET_LIVE_STATUS,
    APCAM_MANUAL_STOP,
    APCAM_GYRO_TEMPERATURE,
    APCAM_GYRO_CALIBRATE,
    APCAM_GYRO_STATUS
};
enum apcam_gyro_result {
    APCAM_GYRO_IDLE,
    APCAM_GYRO_RUNNING,
    APCAM_GYRO_SAVED,
    APCAM_GYRO_ENABLED,
    APCAM_GYRO_MOVING,
    APCAM_GYRO_BUSY,
    APCAM_GYRO_TIMEOUT,
    APCAM_GYRO_FAILED,
    APCAM_GYRO_RESTORE_FAILED
};
struct apcam_manual_packet {
    uint32_t magic, action;
    union {
        uint8_t token[16];
        struct { float roll, pitch, yaw; uint32_t valid; } attitude; // radians in status replies
    };
    float value;
    union { int32_t result; uint32_t sequence; }; // reply result or request motion sequence
};
APC_STATIC_ASSERT(sizeof(struct apcam_manual_packet) == 32, "manual control IPC layout");
#endif
