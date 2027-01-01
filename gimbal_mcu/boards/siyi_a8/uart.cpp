// USART3 (external link) and UART5 (camera board) with circular receive DMA and queued
// transmit DMA. Polled from the main loop, so no serial interrupt can starve control.
// S.Bus on UART6 is not started: its signal inversion is unknown [uart.uart6].
#include "../../drivers/byte_queue.h"
#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

namespace {

constexpr uint32_t RING = 2048;  // 88 ms at 230400 baud
constexpr uint32_t CHUNK = 128;
constexpr uint32_t STUCK_US = 100000;  // a chunk takes 11 ms at 115200 baud

struct Port_Hardware {
    uint32_t base;
    uint32_t baud;
    uint32_t rx_channel;
    uint32_t tx_channel;
};

constexpr Port_Hardware HARDWARE[PORT_COUNT] = {
    {USART3, 115200, 3, 2},
    {UART5, 230400, 8, 1},
};

struct Port_State {
    uint8_t ring[RING];
    uint8_t chunk[CHUNK];
    Gimbal::Byte_Queue<1024> transmit;
    uint32_t read_index;
    uint64_t polled_us;
    uint64_t sent_us;
    bool sending;
    Port_Counters counters;
};

Port_State ports[PORT_COUNT];

uint32_t write_index(const Port_Hardware &hw)
{
    return (RING - reg32(dma1_channel(hw.rx_channel) + DMA_COUNT)) & (RING - 1);
}

}  // namespace

void uarts_init()
{
    for (uint8_t i = 0; i < PORT_COUNT; i++) {
        const Port_Hardware &hw = HARDWARE[i];
        const uint32_t rx = dma1_channel(hw.rx_channel);
        const uint32_t tx = dma1_channel(hw.tx_channel);
        reg32(hw.base + UART_BAUD) = (clock_state.apb1_hz + hw.baud / 2) / hw.baud;
        reg32(hw.base + UART_CTRL2) = 0;
        reg32(hw.base + UART_CTRL3) = 0xC0;
        reg32(hw.base + UART_CTRL1) = 0x200C;
        reg32(rx + DMA_CTRL) = 0;
        reg32(rx + DMA_PERIPHERAL) = hw.base + UART_DAT;
        reg32(rx + DMA_MEMORY) = reinterpret_cast<uint32_t>(ports[i].ring);
        reg32(rx + DMA_COUNT) = RING;
        reg32(rx + DMA_CTRL) = DMA_PRIORITY_HIGH | DMA_MEMORY_STEP | DMA_CIRCULAR | DMA_ENABLE;
        reg32(tx + DMA_CTRL) = 0;
        reg32(tx + DMA_PERIPHERAL) = hw.base + UART_DAT;
        ports[i].polled_us = time_us();
    }
}

bool uarts_poll()
{
    bool running = true;
    for (uint8_t i = 0; i < PORT_COUNT; i++) {
        const Port_Hardware &hw = HARDWARE[i];
        Port_State &port = ports[i];

        // The ring may have been overrun only if nobody looked for a whole ring time.
        const uint64_t now = time_us();
        const uint64_t ring_us = static_cast<uint64_t>(RING) * 10U * 1000000U / hw.baud;
        if (now - port.polled_us >= ring_us) {
            port.read_index = write_index(hw);
            port.counters.receive_overflows++;
        }
        if (port.read_index == write_index(hw)) {
            port.polled_us = now;
        }

        // Overrun, noise and framing flags clear on a status then data read.
        if ((reg32(hw.base + UART_STS) & 0xE) != 0) {
            reg_touch(hw.base + UART_DAT);
            port.counters.line_errors++;
        }

        // A bus error switches the receive channel off for good.
        if ((reg32(dma1_channel(hw.rx_channel) + DMA_CTRL) & DMA_ENABLE) == 0) {
            running = false;
        }
        const uint32_t tx = dma1_channel(hw.tx_channel);
        if (port.sending && reg32(tx + DMA_COUNT) != 0) {
            running = running && now - port.sent_us < STUCK_US;
            continue;
        }
        const size_t count = port.transmit.pop(port.chunk, CHUNK);
        port.sending = count != 0;
        port.sent_us = now;
        if (count != 0) {
            reg32(tx + DMA_CTRL) = 0;
            reg32(DMA1 + DMA_CLEAR) = dma_flags(hw.tx_channel);
            reg32(tx + DMA_MEMORY) = reinterpret_cast<uint32_t>(port.chunk);
            reg32(tx + DMA_COUNT) = count;
            __asm volatile("dsb");
            reg32(tx + DMA_CTRL) = DMA_MEMORY_STEP | DMA_TO_PERIPHERAL | DMA_ENABLE;
        }
    }
    return running;
}

size_t uart_read(Port index, uint8_t *data, size_t capacity)
{
    Port_State &port = ports[index];
    const uint32_t end = write_index(HARDWARE[index]);
    size_t count = 0;
    while (count < capacity && port.read_index != end) {
        data[count++] = port.ring[port.read_index];
        port.read_index = (port.read_index + 1) & (RING - 1);
    }
    return count;
}

size_t uart_write(Port index, const uint8_t *data, size_t length)
{
    if (!ports[index].transmit.push(data, length)) {
        ports[index].counters.transmit_overflows++;
        return 0;
    }
    return length;
}

const Port_Counters &uart_counters(Port index)
{
    return ports[index].counters;
}

}  // namespace Siyi_A8
