#include "pc_link.h"

namespace Gimbal {

namespace {

constexpr uint8_t HOST = 0xD0;
constexpr uint8_t START = 0xAA, CHECK = 0x55, FLAGS = 0xF0, END = 0x66;

}  // namespace

// Whether the bytes held so far can begin a frame. The accepted ranges are those of the
// stock application, which is wider than the loader.
bool Pc_Link_Parser::plausible() const
{
    return (used_ < 1 || header_[0] == START) && (used_ < 2 || header_[1] <= 3) &&
           (used_ < 3 || header_[2] <= 2) && (used_ < 5 || header_[4] == CHECK) &&
           (used_ < 9 || header_[8] == DEVICE) && (used_ < 10 || header_[9] == FLAGS);
}

bool Pc_Link_Parser::feed(uint8_t byte, Pc_Link_Frame &frame)
{
    if (used_ < HEADER) {
        header_[used_++] = byte;
        while (!plausible()) {  // a frame may begin inside the rejected bytes
            used_--;
            for (uint8_t i = 0; i < used_; i++) {
                header_[i] = header_[i + 1];
            }
        }
        received_ = 0;
        return false;
    }
    if (received_ < header_[3]) {
        if (received_ < Pc_Link_Frame::KEPT) {
            payload_[received_] = byte;
        }
        received_++;
        return false;
    }
    const bool complete = byte == END;
    if (complete) {
        frame.command = header_[10];
        frame.length = header_[3];
        for (uint8_t i = 0; i < Pc_Link_Frame::KEPT; i++) {
            frame.payload[i] = i < received_ ? payload_[i] : 0;
        }
    }
    reset();
    if (!complete && byte == START) {
        header_[used_++] = byte;
    }
    return complete;
}

size_t pc_link_reply(uint8_t *out, size_t capacity, uint16_t sequence, uint8_t command,
                     const uint8_t *payload, uint8_t length)
{
    if (capacity < PC_LINK_OVERHEAD + length) {
        return 0;
    }
    const uint8_t header[Pc_Link_Parser::HEADER] = {
        START, 2, 2, length, CHECK, static_cast<uint8_t>(sequence), static_cast<uint8_t>(sequence >> 8),
        Pc_Link_Parser::DEVICE, HOST, FLAGS, command};
    size_t used = 0;
    for (uint8_t byte : header) {
        out[used++] = byte;
    }
    for (uint8_t i = 0; i < length; i++) {
        out[used++] = payload[i];
    }
    out[used++] = END;
    return used;
}

}  // namespace Gimbal
