#include "camera_app/siyi.h"

#include <math.h>
#include <string.h>

static uint16_t get_u16_le(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static void put_u16_le(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

uint16_t ca_crc16(const uint8_t *data, size_t length)
{
    uint16_t crc = 0;
    size_t i;
    unsigned bit;

    for (i = 0; i < length; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000U) != 0U
                      ? (uint16_t)((crc << 1) ^ 0x1021U)
                      : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

int ca_siyi_parse_one(const uint8_t *data, size_t length,
                      struct ca_siyi_packet *packet, size_t *consumed)
{
    uint16_t payload_length;
    uint16_t received_crc;
    size_t total;

    if (consumed != NULL) *consumed = 0;
    if (data == NULL || packet == NULL || length < CA_SIYI_MIN_PACKET) return 0;
    if (data[0] != 0x55U || data[1] != 0x66U) return -1;
    payload_length = get_u16_le(data + 3);
    total = (size_t)payload_length + CA_SIYI_MIN_PACKET;
    if (total > CA_SIYI_MAX_PACKET) return -1;
    if (length < total) return 0;
    received_crc = get_u16_le(data + total - 2U);
    if (received_crc != ca_crc16(data, total - 2U)) return -1;

    packet->control = data[2];
    packet->payload_length = payload_length;
    packet->sequence = get_u16_le(data + 5);
    packet->opcode = data[7];
    packet->payload = data + 8;
    packet->raw = data;
    packet->raw_length = total;
    if (consumed != NULL) *consumed = total;
    return 1;
}

size_t ca_siyi_build(uint8_t *output, size_t capacity, uint8_t control,
                     uint16_t sequence, uint8_t opcode,
                     const uint8_t *payload, uint16_t payload_length)
{
    size_t total = (size_t)payload_length + CA_SIYI_MIN_PACKET;

    if (output == NULL || capacity < total || total > CA_SIYI_MAX_PACKET) return 0;
    output[0] = 0x55;
    output[1] = 0x66;
    output[2] = control;
    put_u16_le(output + 3, payload_length);
    put_u16_le(output + 5, sequence);
    output[7] = opcode;
    if (payload_length != 0U && payload != NULL) {
        memcpy(output + 8, payload, payload_length);
    }
    put_u16_le(output + total - 2U, ca_crc16(output, total - 2U));
    return total;
}

bool ca_siyi_rewrite_payload_byte(uint8_t *packet, size_t length,
                                  size_t payload_offset, uint8_t value)
{
    struct ca_siyi_packet parsed;
    size_t consumed;

    if (ca_siyi_parse_one(packet, length, &parsed, &consumed) != 1 ||
        consumed != length || payload_offset >= parsed.payload_length) {
        return false;
    }
    packet[8U + payload_offset] = value;
    put_u16_le(packet + length - 2U, ca_crc16(packet, length - 2U));
    return true;
}

static void put_u32_le(uint8_t *data, uint32_t value)
{
    put_u16_le(data, (uint16_t)value);
    put_u16_le(data + 2, (uint16_t)(value >> 16));
}

// 0x22: time_boot_ms, then roll, pitch, yaw and body rates as floats
void ca_siyi_pack_attitude(uint8_t *payload, const struct ca_vehicle_state *state)
{
    put_u32_le(payload, state->time_ms);
    memcpy(payload + 4, state->attitude_rad, 12);
    memcpy(payload + 16, state->rates_rad_s, 12);
}

// 0x3e: time_boot_ms, lat, lon (1e7), alt MSL and ellipsoid (cm), NED velocity (mm/s)
void ca_siyi_pack_position(uint8_t *payload, const struct ca_vehicle_state *state)
{
    put_u32_le(payload, state->time_ms);
    put_u32_le(payload + 4, (uint32_t)state->lat_e7);
    put_u32_le(payload + 8, (uint32_t)state->lon_e7);
    // no geoid height in GLOBAL_POSITION_INT: the MSL altitude is sent for both
    put_u32_le(payload + 12, (uint32_t)state->alt_msl_cm);
    put_u32_le(payload + 16, (uint32_t)state->alt_msl_cm);
    for (unsigned i = 0; i < 3U; i++) {
        put_u32_le(payload + 20 + i * 4U, (uint32_t)lrintf(state->velocity_ned_m_s[i] * 1000.0f));
    }
}

bool ca_siyi_vehicle_feed::external_data(const uint8_t *data, size_t length, uint64_t now)
{
    uint8_t work[256];
    bool found = false;
    while (length != 0U) {
        // the kept tail lets a packet split across calls be seen whole
        size_t used = tail_length;
        memcpy(work, tail, used);
        const size_t piece = length < sizeof(work) - used ? length : sizeof(work) - used;
        memcpy(work + used, data, piece);
        used += piece;
        data += piece;
        length -= piece;
        size_t matched_end = 0;
        for (size_t i = 0; i + CA_SIYI_MIN_PACKET <= used; i++) {
            if (work[i] != 0x55U || work[i + 1U] != 0x66U) continue;
            const size_t payload = get_u16_le(work + i + 3U);
            if ((work[i + 7U] != 0x22U || payload != CA_SIYI_ATTITUDE_LENGTH) &&
                (work[i + 7U] != 0x3eU || payload != CA_SIYI_POSITION_LENGTH)) continue;
            struct ca_siyi_packet packet;
            size_t consumed;
            if (i + CA_SIYI_MIN_PACKET + payload <= used &&
                ca_siyi_parse_one(work + i, CA_SIYI_MIN_PACKET + payload, &packet, &consumed) == 1) {
                // UART traffic pauses the feed without taking over tunnel replies.
                client_ms = now;
                found = true;
                matched_end = i + consumed;
                i = matched_end - 1U;
            }
        }
        const size_t remaining = used - matched_end;
        tail_length = (uint8_t)(remaining < sizeof(tail) ? remaining : sizeof(tail));
        memcpy(tail, work + used - tail_length, tail_length);
    }
    return found;
}

void ca_siyi_vehicle_feed::client_sent(const ca_siyi_packet &packet, uint64_t now)
{
    if (packet.opcode == 0x22U && packet.payload_length == CA_SIYI_ATTITUDE_LENGTH)
        own_attitude = false;
    else if (packet.opcode == 0x3eU && packet.payload_length == CA_SIYI_POSITION_LENGTH)
        own_position = false;
    else
        return;
    client_ms = now;
}

bool ca_siyi_vehicle_feed::own_reply(uint8_t opcode, uint8_t control) const
{
    // MT11 assigns its own reply sequences. Give the latest sender of each
    // opcode priority even if the previous sender never got a reply.
    return (control & 2U) && ((opcode == 0x22U && own_attitude) || (opcode == 0x3eU && own_position));
}

bool ca_siyi_vehicle_feed::log_reply(const uint8_t *data, size_t length, uint64_t now)
{
    // Sample only valid ACKs to our own feed, independently for each opcode.
    if (length < CA_SIYI_MIN_PACKET || !own_reply(data[7], data[2])) return true;
    ca_siyi_packet packet;
    size_t consumed;
    if (ca_siyi_parse_one(data, length, &packet, &consumed) != 1 || consumed != length) return true;
    uint64_t &last = packet.opcode == 0x22U ? attitude_reply_log_ms : position_reply_log_ms;
    if (last && now - last < 1000U) return false;
    last = now;
    return true;
}

bool ca_siyi_opcode_known(uint8_t opcode)
{
    switch (opcode) {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07:
    case 0x08:
    case 0x0a:
    case 0x0b:
    case 0x0c:
    case 0x0d:
    case 0x0e:
    case 0x0f:
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13:
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x19:
    case 0x1a:
    case 0x1b:
    case 0x20:
    case 0x21:
    case 0x22:
    case 0x25:
    case 0x26:
    case 0x27:
    case 0x28:
    case 0x29:
    case 0x2a:
    case 0x30:
    case 0x32:
    case 0x33:
    case 0x34:
    case 0x35:
    case 0x37:
    case 0x38:
    case 0x39:
    case 0x3a:
    case 0x3b:
    case 0x3c:
    case 0x3e:
    case 0x40:
    case 0x42:
    case 0x43:
    case 0x44:
    case 0x45:
    case 0x46:
    case 0x47:
    case 0x48:
    case 0x49:
    case 0x4d:
    case 0x4e:
    case 0x4f:
    case 0x50:
    case 0x51:
    case 0x52:
    case 0x53:
    case 0x54:
    case 0x55:
    case 0x56:
    case 0x57:
    case 0x5f:
    case 0x60:
    case 0x61:
    case 0x62:
    case 0x63:
    case 0x71:
    case 0x81:
    case 0x82:
    case 0x83:
    case 0xfa:
    case 0xfb:
    case 0xfc:
    case 0xfd:
    case 0xfe:
        return true;
    default:
        return false;
    }
}
