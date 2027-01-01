#include "frames.h"

namespace Gimbal {
namespace Protocol {
namespace {

constexpr uint8_t MAVLINK1_START = 0xFE;
constexpr uint8_t MAVLINK2_START = 0xFD;
constexpr uint8_t MAVLINK2_SIGNED = 0x01;

constexpr Scan bad()
{
    return {Scan::Result::BAD, 0, Frame::Kind::A8};
}

constexpr Scan more(size_t size)
{
    return {Scan::Result::MORE, static_cast<uint16_t>(size), Frame::Kind::A8};
}

constexpr Scan complete(Frame::Kind kind, size_t size)
{
    return {Scan::Result::COMPLETE, static_cast<uint16_t>(size), kind};
}

Scan scan_mavlink(const uint8_t *data, size_t size, bool accept_unknown)
{
    const bool v2 = data[0] == MAVLINK2_START;
    if (!v2 && data[0] != MAVLINK1_START) {
        return bad();
    }
    const size_t header = v2 ? 10 : 6;
    if (size < header) {
        return more(header);
    }
    if (v2 && (data[2] & ~MAVLINK2_SIGNED)) {
        return bad();
    }
    const uint32_t id = v2 ? data[7] | (data[8] << 8) | (static_cast<uint32_t>(data[9]) << 16) : data[5];
    uint8_t extra = 0;
    const bool known = mavlink_crc_extra(id, extra);
    const size_t checked = header + data[1];
    const size_t total = checked + 2 + (v2 && (data[2] & MAVLINK2_SIGNED) ? 13 : 0);
    if (size < total) {
        return more(total);
    }
    if (known) {
        const uint16_t crc = crc16_mavlink(&extra, 1, crc16_mavlink(data + 1, checked - 1));
        if (crc != get_u16(data + checked)) {
            return bad();
        }
    } else if (!accept_unknown) {
        // The message's own byte ends the checksum. Any value that completes it will do, so
        // that the contents are skipped as a whole and never searched for SDK packets.
        const uint16_t body = crc16_mavlink(data + 1, checked - 1);
        for (unsigned guess = 0; guess < 256; guess++) {
            extra = static_cast<uint8_t>(guess);
            if (crc16_mavlink(&extra, 1, body) == get_u16(data + checked)) {
                return complete(Frame::Kind::UNKNOWN_MAVLINK, total);
            }
        }
        return bad();
    }
    return complete(Frame::Kind::MAVLINK, total);
}

}  // namespace

Scan scan_a8(const uint8_t *data, size_t size)
{
    if (data[0] != 0xAA) {
        return bad();
    }
    if (size < 5) {
        return more(5);
    }
    if (data[2] != 2 || crc8_maxim(data, 4) != data[4]) {
        return bad();
    }
    const size_t total = A8_OVERHEAD + data[3];
    if (size < total) {
        return more(total);
    }
    return crc16_xmodem(data, total - 2) == get_u16(data + total - 2) ? complete(Frame::Kind::A8, total)
                                                                     : bad();
}

Scan scan_siyi(const uint8_t *data, size_t size)
{
    if (data[0] != 0x55 || (size >= 2 && data[1] != 0x66)) {
        return bad();
    }
    if (size < SIYI_HEADER_SIZE) {
        return more(size < 2 ? 2 : SIYI_HEADER_SIZE);
    }
    const size_t total = SIYI_OVERHEAD + get_u16(data + 3);
    if (data[2] > 3 || total > SIYI_FRAME_MAX) {
        return bad();
    }
    if (size < total) {
        return more(total);
    }
    return crc16_xmodem(data, total - 2) == get_u16(data + total - 2) ? complete(Frame::Kind::SIYI, total)
                                                                     : bad();
}

Scan scan_external(const uint8_t *data, size_t size)
{
    return data[0] == 0x55 ? scan_siyi(data, size) : scan_mavlink(data, size, false);
}

Scan scan_camera_stream(const uint8_t *data, size_t size)
{
    return data[0] == 0x55 ? scan_siyi(data, size) : scan_mavlink(data, size, true);
}

size_t build_a8(uint8_t *out, size_t capacity, uint8_t flags, uint16_t sequence, uint8_t command,
                const uint8_t *payload, size_t size)
{
    const size_t total = A8_OVERHEAD + size;
    if (size > A8_PAYLOAD_MAX || total > capacity) {
        return 0;
    }
    out[0] = 0xAA;
    out[1] = flags;
    out[2] = 2;
    out[3] = static_cast<uint8_t>(size);
    out[4] = crc8_maxim(out, 4);
    put_u16(out + 5, sequence);
    out[7] = 0x2E;  // gimbal to camera
    out[8] = 0x2C;
    out[9] = 0x6B;
    out[10] = command;
    if (size) {
        memcpy(out + A8_HEADER_SIZE, payload, size);
    }
    put_u16(out + total - 2, crc16_xmodem(out, total - 2));
    return total;
}

size_t build_siyi(uint8_t *out, size_t capacity, uint8_t control, uint16_t sequence,
                  uint8_t opcode, const uint8_t *payload, size_t size)
{
    const size_t total = SIYI_OVERHEAD + size;
    if (total > SIYI_FRAME_MAX || total > capacity) {
        return 0;
    }
    out[0] = 0x55;
    out[1] = 0x66;
    out[2] = control;
    put_u16(out + 3, static_cast<uint16_t>(size));
    put_u16(out + 5, sequence);
    out[7] = opcode;
    if (size) {
        memcpy(out + SIYI_HEADER_SIZE, payload, size);
    }
    put_u16(out + total - 2, crc16_xmodem(out, total - 2));
    return total;
}

size_t build_mavlink2(uint8_t *out, size_t capacity, uint8_t sequence, uint8_t system,
                      uint8_t component, uint32_t message_id, const uint8_t *payload, size_t size)
{
    uint8_t extra;
    while (size > 1 && payload[size - 1] == 0) {
        size--;  // MAVLink 2 drops trailing zeros
    }
    if (size == 0 || size > 255 || 12 + size > capacity || !mavlink_crc_extra(message_id, extra)) {
        return 0;
    }
    out[0] = MAVLINK2_START;
    out[1] = static_cast<uint8_t>(size);
    out[2] = 0;
    out[3] = 0;
    out[4] = sequence;
    out[5] = system;
    out[6] = component;
    out[7] = static_cast<uint8_t>(message_id);
    out[8] = static_cast<uint8_t>(message_id >> 8);
    out[9] = static_cast<uint8_t>(message_id >> 16);
    memcpy(out + 10, payload, size);
    put_u16(out + 10 + size, crc16_mavlink(&extra, 1, crc16_mavlink(out + 1, 9 + size)));
    return 12 + size;
}

Mavlink_View view_mavlink(const uint8_t *data)
{
    if (data[0] == MAVLINK2_START) {
        return {2, data[5], data[6], data[7] | (data[8] << 8) | (static_cast<uint32_t>(data[9]) << 16),
                data + 10, data[1]};
    }
    return {1, data[3], data[4], data[5], data + 6, data[1]};
}

}  // namespace Protocol
}  // namespace Gimbal
