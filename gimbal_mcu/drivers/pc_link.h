// Framing of the factory "pc link" protocol. Portable. One byte costs a small, fixed amount
// of work, whatever the input, and no input can make the parser wait for ever: the caller
// resets it after a pause in the traffic.
//
//   AA, flags, 02, payload length, 55, sequence (2, little endian), source, destination,
//   F0, command, payload, 66
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Gimbal {

struct Pc_Link_Frame {
    static constexpr uint8_t KEPT = 8;
    uint8_t command;
    uint8_t length;         // as sent. Only the first KEPT bytes of the payload are stored
    uint8_t payload[KEPT];
};

class Pc_Link_Parser {
public:
    static constexpr uint8_t DEVICE = 0x2E;
    static constexpr uint8_t HEADER = 11;

    // True when this byte completed a frame addressed to the gimbal MCU.
    bool feed(uint8_t byte, Pc_Link_Frame &frame);
    void reset() { used_ = 0; received_ = 0; }
    bool idle() const { return used_ == 0; }

private:
    bool plausible() const;

    uint8_t header_[HEADER];
    uint8_t used_;      // header bytes held, HEADER while the payload arrives
    uint16_t received_;
    uint8_t payload_[Pc_Link_Frame::KEPT];
};

constexpr size_t PC_LINK_OVERHEAD = Pc_Link_Parser::HEADER + 1;

// Writes a reply as the stock application frames it. Returns its size, or 0 if it does not fit.
size_t pc_link_reply(uint8_t *out, size_t capacity, uint16_t sequence, uint8_t command,
                     const uint8_t *payload, uint8_t length);

}  // namespace Gimbal
