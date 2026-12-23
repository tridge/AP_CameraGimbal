#pragma once
#include "camera_app/binlog.h"
#include <string.h>

// Private gimbal link 11. Camera-originated replies only.
static constexpr uint8_t CA_GYRO_CALIBRATION = 0x78;
static constexpr uint8_t CA_IMU_SNAPSHOT = 0x79;
static constexpr uint8_t CA_GIMBAL_DRIVE = 0x7a;

struct ca_siyi_gyro {
    uint64_t temperature_ms;
    float temperature;
    bool checked_motion, moving, poll_received;
    uint8_t result;

    void receive(uint8_t cmd, const uint8_t *p, size_t len, uint64_t now)
    {
        if (cmd == CA_GYRO_CALIBRATION) {
            if (len == 2 && p[0] == 2 && p[1] <= 1) {
                checked_motion = true;
                moving = p[1] != 0;
            } else if (len == 3 && p[0] == 0 && p[1] <= 1) {
                poll_received = true;
                if (p[1]) result = p[2] ? p[2] : 0xff;
            }
            return;
        }
        if (cmd != CA_IMU_SNAPSHOT || len != 38) return;
        // UART 11/79 is nine little-endian signed words, a constant 1 and
        // heater state. The MCU divides bias-corrected gyro counts by 6.5
        // before truncating. Keep its filtered norms and native IMU axes.
        int32_t v[9];
        memcpy(v, p, sizeof(v));
        constexpr float gyro_scale = 6.5f * 1000.0f / 32768.0f;
        temperature = v[8] * 0.01f;
        temperature_ms = now;
        CA_BINLOG(CA_LOG_GIMU, ca_log_gimu,
            .gx=v[0]*gyro_scale, .gy=v[1]*gyro_scale, .gz=v[2]*gyro_scale, .gn=v[3]*gyro_scale,
            .ax=v[4]*0.01f, .ay=v[5]*0.01f, .az=v[6]*0.01f, .an=v[7]*0.01f,
            .temp=temperature, .heater=p[37]);
    }
};

struct ca_backend;
ca_siyi_gyro &ca_backend_gyro(ca_backend *backend);
int ca_backend_gyro_command(ca_backend *backend, uint8_t command, uint8_t action);
