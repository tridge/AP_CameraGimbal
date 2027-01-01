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
constexpr uint32_t CONTROL_1 = 0x200C, CONTROL_3 = 0xC0;
constexpr uint32_t OVERRUN = 8, LINE_ERRORS = 0xE;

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
    uint64_t moved_us;  // the receiver last took a byte or had no overrun
    uint32_t seen_index;
    bool sending;
    bool stopped;  // failed, and waiting for its next slow retry
    Gimbal::Recovery recovery;
    Port_Counters counters;
};

Port_State ports[PORT_COUNT];

uint32_t write_index(const Port_Hardware &hw)
{
    return (RING - reg32(dma1_channel(hw.rx_channel) + DMA_COUNT)) & (RING - 1);
}

void stop(uint8_t i)
{
    const Port_Hardware &hw = HARDWARE[i];
    reg32(dma1_channel(hw.rx_channel) + DMA_CTRL) = 0;
    reg32(dma1_channel(hw.tx_channel) + DMA_CTRL) = 0;
    reg32(hw.base + UART_CTRL1) = 0;
}

// Also restarts a port that has stopped. Whatever it held is lost.
void start(uint8_t i)
{
    const Port_Hardware &hw = HARDWARE[i];
    Port_State &port = ports[i];
    const uint32_t rx = dma1_channel(hw.rx_channel);
    const uint32_t tx = dma1_channel(hw.tx_channel);
    stop(i);
    reg32(DMA1 + DMA_CLEAR) = dma_flags(hw.rx_channel) | dma_flags(hw.tx_channel);
    reg32(hw.base + UART_BAUD) = (clock_state.apb1_hz + hw.baud / 2) / hw.baud;
    reg32(hw.base + UART_CTRL2) = 0;
    reg32(hw.base + UART_CTRL3) = CONTROL_3;
    reg32(hw.base + UART_CTRL1) = CONTROL_1;
    reg32(rx + DMA_PERIPHERAL) = hw.base + UART_DAT;
    reg32(rx + DMA_MEMORY) = reinterpret_cast<uint32_t>(port.ring);
    reg32(rx + DMA_COUNT) = RING;
    reg32(rx + DMA_CTRL) = DMA_PRIORITY_HIGH | DMA_MEMORY_STEP | DMA_CIRCULAR | DMA_ENABLE;
    reg32(tx + DMA_PERIPHERAL) = hw.base + UART_DAT;
    port.transmit.clear();
    port.sending = false;
    port.stopped = false;
    port.read_index = 0;
    port.seen_index = 0;
    port.polled_us = time_us();
    port.moved_us = port.polled_us;
}

// Clears line errors and tells whether the port has stopped working. Line errors alone,
// however many, are no fault of the port: a shorted or noisy cable must not restart it.
bool faulty(const Port_Hardware &hw, Port_State &port, uint64_t now)
{
    // Overrun, noise and framing flags clear on a status then data read.
    const uint32_t errors = reg32(hw.base + UART_STS) & LINE_ERRORS;
    if (errors != 0) {
        reg_touch(hw.base + UART_DAT);
        port.counters.line_errors++;
    }
    const uint32_t index = write_index(hw);
    if ((errors & OVERRUN) == 0 || index != port.seen_index) {
        port.moved_us = now;
    }
    port.seen_index = index;
    return (reg32(dma1_channel(hw.rx_channel) + DMA_CTRL) & DMA_ENABLE) == 0 ||
           reg32(hw.base + UART_CTRL1) != CONTROL_1 || reg32(hw.base + UART_CTRL3) != CONTROL_3 ||
           now - port.moved_us >= STUCK_US ||
           (port.sending && reg32(dma1_channel(hw.tx_channel) + DMA_COUNT) != 0 &&
            now - port.sent_us >= STUCK_US);
}

}  // namespace

void uarts_init()
{
    for (uint8_t i = 0; i < PORT_COUNT; i++) {
        start(i);
    }
}

// Takes a bounded time whatever the lines do, and never touches anything that control uses.
void uarts_poll()
{
    for (uint8_t i = 0; i < PORT_COUNT; i++) {
        const Port_Hardware &hw = HARDWARE[i];
        Port_State &port = ports[i];
        const uint64_t now = time_us();
        const bool fault = faulty(hw, port, now);
        if (port.recovery.step(fault, now)) {
            port.counters.restarts++;
            start(i);  // again
        } else if (fault && port.recovery.health() == Link_Health::FAILED) {
            stop(i);
            port.stopped = true;
        }
        if (fault) {
            continue;
        }

        // The ring may have been overrun only if nobody looked for a whole ring time.
        const uint64_t ring_us = static_cast<uint64_t>(RING) * 10U * 1000000U / hw.baud;
        if (now - port.polled_us >= ring_us) {
            port.read_index = write_index(hw);
            port.counters.receive_overflows++;
        }
        if (port.read_index == write_index(hw)) {
            port.polled_us = now;
        }

        const uint32_t tx = dma1_channel(hw.tx_channel);
        if (port.sending && reg32(tx + DMA_COUNT) != 0) {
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
}

Link_Health uart_health(Port index)
{
    return ports[index].recovery.health();
}

size_t uart_read(Port index, uint8_t *data, size_t capacity)
{
    Port_State &port = ports[index];
    if (port.stopped) {
        return 0;
    }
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
    if (ports[index].stopped || !ports[index].transmit.push(data, length)) {
        ports[index].counters.transmit_overflows++;
        return 0;
    }
    return length;
}

bool uart_wants_data(Port index)
{
    return !ports[index].stopped && ports[index].transmit.used() < CHUNK;
}

const Port_Counters &uart_counters(Port index)
{
    return ports[index].counters;
}

}  // namespace Siyi_A8
