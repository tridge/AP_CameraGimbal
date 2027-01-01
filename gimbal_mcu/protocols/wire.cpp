#include "wire.h"

#include <string.h>

#include "mavlink_crc_extra.inc"

namespace Gimbal {
namespace Protocol {

float get_float(const uint8_t *data)
{
    const uint32_t bits = get_u32(data);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

void put_u16(uint8_t *data, uint16_t value)
{
    data[0] = static_cast<uint8_t>(value);
    data[1] = static_cast<uint8_t>(value >> 8);
}

void put_u32(uint8_t *data, uint32_t value)
{
    put_u16(data, static_cast<uint16_t>(value));
    put_u16(data + 2, static_cast<uint16_t>(value >> 16));
}

void put_float(uint8_t *data, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    put_u32(data, bits);
}

uint8_t crc8_maxim(const uint8_t *data, size_t size)
{
    uint8_t crc = 0;
    while (size--) {
        crc ^= *data++;
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = static_cast<uint8_t>((crc & 1U) ? (crc >> 1) ^ 0x8CU : crc >> 1);
        }
    }
    return crc;
}

uint16_t crc16_xmodem(const uint8_t *data, size_t size)
{
    uint16_t crc = 0;
    while (size--) {
        uint8_t x = static_cast<uint8_t>((crc >> 8) ^ *data++);
        x ^= static_cast<uint8_t>(x >> 4);
        crc = static_cast<uint16_t>((crc << 8) ^ (x << 12) ^ (x << 5) ^ x);
    }
    return crc;
}

uint16_t crc16_mavlink(const uint8_t *data, size_t size, uint16_t crc)
{
    while (size--) {
        uint8_t x = static_cast<uint8_t>(*data++ ^ (crc & 0xFFU));
        x ^= static_cast<uint8_t>(x << 4);
        crc = static_cast<uint16_t>((crc >> 8) ^ (x << 8) ^ (x << 3) ^ (x >> 4));
    }
    return crc;
}

bool mavlink_crc_extra(uint32_t message_id, uint8_t &extra)
{
    size_t low = 0;
    size_t high = sizeof(crc_extra_id) / sizeof(crc_extra_id[0]);
    while (low < high) {
        const size_t middle = (low + high) / 2;
        if (crc_extra_id[middle] < message_id) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low == sizeof(crc_extra_id) / sizeof(crc_extra_id[0]) || crc_extra_id[low] != message_id) {
        return false;
    }
    extra = crc_extra_value[low];
    return true;
}

}  // namespace Protocol
}  // namespace Gimbal
