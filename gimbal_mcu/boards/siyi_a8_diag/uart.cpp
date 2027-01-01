#include "uart.h"
#include "board.h"

namespace Diagnostic {

// Synthetic PL011. No pins, IRQs or DMA.
static volatile uint32_t *const uart = reinterpret_cast<volatile uint32_t *>(Board::uart);

void Uart::init()
{
    uart[0x24/4] = 6;
    uart[0x28/4] = 33; // 24 MHz, nominal 230400 baud
    uart[0x2c/4] = 0x70;
    uart[0x30/4] = 0x301;
}

static uint8_t crc8(const uint8_t *data)
{
    uint8_t crc = 0;
    for (unsigned i = 0; i < 4; i++) {
        crc ^= data[i];
        for (unsigned j = 0; j < 8; j++) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0x8c : 0);
        }
    }
    return crc;
}

static uint16_t crc16(const uint8_t *data, unsigned size)
{
    uint16_t crc = 0;
    while (size--) {
        crc ^= uint16_t(*data++) << 8;
        for (unsigned i = 0; i < 8; i++) {
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
        }
    }
    return crc;
}

static bool valid_crc(const uint8_t *data, unsigned size)
{
    return crc16(data, size - 2) == (data[size - 2] | (data[size - 1] << 8));
}

static void append_crc(uint8_t *data, unsigned size)
{
    const uint16_t crc = crc16(data, size - 2);
    data[size - 2] = crc;
    data[size - 1] = crc >> 8;
}

void Uart::pose_reply() const
{
    // Diagnostic fixture only. Echo both sequences and return fixed zero pose/rates.
    uint8_t reply[35] = {0xaa, 10, 2, 22, 0, frame[5], frame[6], 46, 44, 107, 22,
                         0x55, 0x66, 2, 12, 0, frame[16], frame[17], 13};
    reply[4] = crc8(reply);
    append_crc(reply + 11, 22);
    append_crc(reply, sizeof(reply));
    for (uint8_t byte : reply) {
        uart[0] = byte;
    }
}

bool Uart::parse()
{
    const uint8_t n = frame[3];
    const uint8_t *sdk = frame + 11;
    if (crc8(frame) != frame[4] || !valid_crc(frame, n + 13) ||
        n < 10 || sdk[3] != n - 10 || sdk[4] || !valid_crc(sdk, n)) {
        checksum++;
        return false;
    }
    if (frame[1] != 8 || frame[2] != 2 || frame[7] != 44 || frame[8] != 46 ||
        frame[9] != 107 || frame[10] != 22 || sdk[0] != 0x55 || sdk[1] != 0x66 || sdk[2] != 1) {
        destination++;
        return false;
    }
    if (sdk[7] == 13 && n == 10) {
        pose_reply();
    } else if (sdk[7] == 0xf1 && n == 10) {
        return true; // synthetic fault clear, never arm
    } else {
        opcode = sdk[7];
        rejected++;
    }
    return false;
}

bool Uart::poll(uint64_t now_us)
{
    opcode = 0;
    if (prefix && now_us - last_rx_us > Board::parser_timeout_us) {
        prefix = 0;
        timeout++;
    }
    // Stage a whole burst before dispatch. On overflow drop the entire burst,
    // including any valid leading frame. Bound the work even on a stuck FIFO.
    uint8_t queue[32];
    unsigned count = 0;
    while (count < 64 && !(uart[0x18/4] & 0x10)) {
        const uint8_t byte = uart[0];
        if (count < sizeof(queue)) {
            queue[count] = byte;
        }
        count++;
    }
    if (discard || count > sizeof(queue)) {
        if (!discard) {
            overflow++;
        }
        discard = !(uart[0x18/4] & 0x10);
        prefix = 0;
        return false;
    }
    bool clear = false;
    for (unsigned i = 0; i < count; i++) {
        if (!prefix && queue[i] != 0xaa) {
            continue;
        }
        last_rx_us = now_us;
        frame[prefix++] = queue[i];
        if (prefix == 4 && frame[3] > sizeof(frame) - 13) {
            prefix = 0;
            checksum++;
        } else if (prefix >= 13 && prefix == 13U + frame[3]) {
            clear = parse();
            prefix = 0;
        }
    }
    return clear;
}

} // namespace Diagnostic
