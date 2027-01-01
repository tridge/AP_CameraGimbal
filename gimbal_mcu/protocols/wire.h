// Little-endian fields and the checksums of the three wire formats.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Gimbal {
namespace Protocol {

inline uint16_t get_u16(const uint8_t *data)
{
    return static_cast<uint16_t>(data[0] | (data[1] << 8));
}

inline int16_t get_i16(const uint8_t *data)
{
    return static_cast<int16_t>(get_u16(data));
}

inline uint32_t get_u32(const uint8_t *data)
{
    return get_u16(data) | (static_cast<uint32_t>(get_u16(data + 2)) << 16);
}

float get_float(const uint8_t *data);
void put_u16(uint8_t *data, uint16_t value);
void put_u32(uint8_t *data, uint32_t value);
void put_float(uint8_t *data, float value);

uint8_t crc8_maxim(const uint8_t *data, size_t size);
// CRC-16/XMODEM: private link and SIYI SDK.
uint16_t crc16_xmodem(const uint8_t *data, size_t size);
// CRC-16/MCRF4XX, as MAVLink uses it. Start from 0xFFFF.
uint16_t crc16_mavlink(const uint8_t *data, size_t size, uint16_t crc = 0xFFFF);

// The per-message seed. False if the message is not in the generated table.
bool mavlink_crc_extra(uint32_t message_id, uint8_t &extra);

}  // namespace Protocol
}  // namespace Gimbal
