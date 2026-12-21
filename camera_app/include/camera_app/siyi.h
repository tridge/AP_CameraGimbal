#ifndef CAMERA_APP_SIYI_H
#define CAMERA_APP_SIYI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CA_SIYI_MIN_PACKET 10U
#define CA_SIYI_MAX_PACKET 2048U

struct ca_siyi_packet {
    uint8_t control;
    uint16_t payload_length;
    uint16_t sequence;
    uint8_t opcode;
    const uint8_t *payload;
    const uint8_t *raw;
    size_t raw_length;
};

uint16_t ca_crc16(const uint8_t *data, size_t length);
int ca_siyi_parse_one(const uint8_t *data, size_t length,
                      struct ca_siyi_packet *packet, size_t *consumed);
size_t ca_siyi_build(uint8_t *output, size_t capacity, uint8_t control,
                     uint16_t sequence, uint8_t opcode,
                     const uint8_t *payload, uint16_t payload_length);
bool ca_siyi_rewrite_payload_byte(uint8_t *packet, size_t length,
                                  size_t payload_offset, uint8_t value);
bool ca_siyi_opcode_known(uint8_t opcode);

/* Vehicle state fed to the gimbal controller's attitude estimator. */
struct ca_vehicle_state {
    uint32_t time_ms;
    float attitude_rad[3];      // roll, pitch, yaw
    float rates_rad_s[3];       // body rates
    bool have_position;
    int32_t lat_e7, lon_e7;
    int32_t alt_msl_cm;
    float velocity_ned_m_s[3];
};
#define CA_SIYI_ATTITUDE_LENGTH 28U // 0x22 payload
#define CA_SIYI_POSITION_LENGTH 32U // 0x3e payload
void ca_siyi_pack_attitude(uint8_t *payload, const struct ca_vehicle_state *state);
void ca_siyi_pack_position(uint8_t *payload, const struct ca_vehicle_state *state);

struct ca_siyi_vehicle_feed {
    uint8_t tail[CA_SIYI_MIN_PACKET + CA_SIYI_POSITION_LENGTH - 1U];
    uint8_t tail_length;
    uint64_t client_ms;
    bool own_attitude, own_position;
    uint64_t pair_log_ms, attitude_reply_log_ms, position_reply_log_ms;

    bool client_active(uint64_t now) const { return client_ms && now - client_ms < 2000U; }
    void client_sent(const ca_siyi_packet &packet, uint64_t now);
    bool external_data(const uint8_t *data, size_t length, uint64_t now);
    bool own_reply(uint8_t opcode, uint8_t control) const;
    bool log_pair(uint64_t now) const { return !pair_log_ms || now - pair_log_ms >= 1000U; }
    bool log_reply(const uint8_t *data, size_t length, uint64_t now);
};

#endif
