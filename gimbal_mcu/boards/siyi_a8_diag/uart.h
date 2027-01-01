#pragma once

#include <stdint.h>

namespace Diagnostic {

class Uart {
public:
    void init();
    bool poll(uint64_t now_us);
    uint32_t prefix;
    uint32_t checksum;
    uint32_t timeout;
    uint32_t destination;
    uint32_t overflow;
    uint32_t rejected;
    uint32_t opcode;

private:
    bool parse();
    void pose_reply() const;
    bool discard;
    uint8_t frame[35];
    uint64_t last_rx_us;
};

} // namespace Diagnostic
