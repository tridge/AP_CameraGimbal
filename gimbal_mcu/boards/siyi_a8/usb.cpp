// Full-speed USB device with one CDC-ACM serial port, on the peripheral at 0x40005C00.
// Every register value was compared with the original loader and application while they ran
// (tests/usb_suite.py). Differences are deliberate and listed there.
#include "usb.h"

#include "../../drivers/byte_queue.h"
#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

namespace {

constexpr uint32_t USB_EP = 0x40005C00, USB_CTRL = 0x40005C40, USB_STS = 0x40005C44;
constexpr uint32_t USB_ADDR = 0x40005C4C, USB_TABLE = 0x40005C50, USB_MEMORY = 0x40006000;
constexpr uint32_t USB_PULL_UP = 0x40001820, PULL_UP_ON = 1U << 28;
constexpr uint32_t APB1_USB = 1U << 23, CFG_USB_DIV3 = 3U << 22;  // 144 MHz / 3
constexpr uint32_t NVIC_ISPR = 0xE000E200, IRQ_USB = 20;
constexpr uint32_t USB_PRIORITY = 0xC0;

constexpr uint32_t CTRL_RESET = 1U;
constexpr uint32_t STS_TRANSFER = 1U << 15, STS_RESET = 1U << 10, STS_FRAME = 1U << 9;
constexpr uint32_t CTRL_RUN = STS_TRANSFER | STS_RESET | STS_FRAME;

// Endpoint register. The state and toggle bits flip where a one is written, the two
// completion flags clear where a zero is written.
constexpr uint32_t RX_DONE = 1U << 15, RX_TOGGLE = 1U << 14, RX_STATE = 3U << 12, IS_SETUP = 1U << 11;
constexpr uint32_t TX_DONE = 1U << 7, TX_TOGGLE = 1U << 6, TX_STATE = 3U << 4;
constexpr uint32_t PLAIN = 0x070F;
constexpr uint32_t TYPE_BULK = 0U << 9, TYPE_CONTROL = 1U << 9, TYPE_INTERRUPT = 3U << 9;
enum Endpoint_State : uint32_t { DISABLED, STALL, NAK, VALID };
constexpr uint32_t rx(uint32_t state) { return state << 12; }
constexpr uint32_t tx(uint32_t state) { return state << 4; }

constexpr uint32_t PACKET = 64;
enum Endpoint : uint32_t { CONTROL, DATA_IN, NOTIFY, DATA_OUT, ENDPOINT_COUNT };
constexpr uint32_t CONTROL_RX = 0x40, CONTROL_TX = 0xA0, IN_BUFFER = 0xE0, NOTIFY_BUFFER = 0x120;
// Room as stock sets it. Under STM32F1 rules it means 96 bytes, so each receive buffer has 96.
constexpr uint32_t OUT_BUFFER = 0x130, ROOM = 0x8800;

const uint8_t DEVICE_DESCRIPTOR[] = {18, 1, 0x00, 0x02, 2, 0, 0, 64, 0x83, 0x04, 0x40, 0x57, 0, 2, 1, 2, 3, 1};
const uint8_t CONFIGURATION[] = {
    9, 2, 67, 0, 2, 1, 0, 0xC0, 50,        // self powered, 100 mA
    9, 4, 0, 0, 1, 2, 2, 1, 0,             // communication interface
    5, 0x24, 0, 0x10, 1,                   // CDC 1.10
    5, 0x24, 1, 0, 1, 4, 0x24, 2, 2, 5, 0x24, 6, 0, 1,
    7, 5, 0x82, 3, 8, 0, 0xFF,             // notifications, never sent
    9, 4, 1, 0, 2, 0x0A, 0, 0, 0,          // data interface
    7, 5, 0x03, 2, 64, 0, 0, 7, 5, 0x81, 2, 64, 0, 0};
static_assert(sizeof(CONFIGURATION) == 67, "configuration length");

struct String {
    uint8_t size;       // as stock declares it, padded with zeros
    char text[16];
};
const String STRINGS[] = {{4, ""}, {38, "NATIONS"}, {50, "N32G4FR Port  "}, {26, "N32G4FR"}};

enum class Stage : uint8_t { IDLE, SEND, AWAIT_STATUS, RECEIVE, SEND_STATUS };

Stage stage;
uint8_t reply[PACKET];          // control data built at run time
const uint8_t *source;
uint32_t remaining;
bool send_empty;                // the data ends on a full packet and is shorter than asked for
uint8_t new_address;
uint8_t configuration;
uint8_t line_coding[7];

Gimbal::Byte_Queue<512> transmit;
bool sending, full_packet_last;
bool receive_waits;             // the serial endpoint refuses packets until the next frame

Usb_Counters counters;
volatile uint32_t beats;
volatile bool beat_wanted;
uint32_t seen_beats, good_checks, bad_checks;
uint64_t next_check_us;
bool tried, started, serviced;
volatile bool reply_taken;  // a host acknowledged a reply to a request

volatile uint32_t &endpoint(uint32_t n)
{
    return reg32(USB_EP + 4 * n);
}

// Sets the masked state and toggle bits and clears the given completion flags, in one write.
void endpoint_set(uint32_t n, uint32_t mask, uint32_t bits, uint32_t finished = 0)
{
    const uint32_t now = endpoint(n);
    endpoint(n) = (now & PLAIN) | ((RX_DONE | TX_DONE) & ~finished) | ((now ^ bits) & mask);
}

void endpoint_open(uint32_t n, uint32_t type, uint32_t bits)
{
    const uint32_t now = endpoint(n);
    endpoint(n) = type | n | ((now ^ bits) & (RX_STATE | RX_TOGGLE | TX_STATE | TX_TOGGLE));
}

// Packet memory: 256 halfwords, each at the start of its own 32-bit slot.
volatile uint16_t &packet_half(uint32_t offset)
{
    return reg16(USB_MEMORY + 2 * offset);
}

void table_set(uint32_t n, uint32_t tx_buffer, uint32_t rx_buffer, uint32_t rx_room)
{
    packet_half(8 * n) = static_cast<uint16_t>(tx_buffer);
    packet_half(8 * n + 2) = 0;
    packet_half(8 * n + 4) = static_cast<uint16_t>(rx_buffer);
    packet_half(8 * n + 6) = static_cast<uint16_t>(rx_room);
}

void packet_write(uint32_t n, uint32_t buffer, const uint8_t *data, uint32_t length)
{
    for (uint32_t i = 0; i < length; i += 2) {
        const uint32_t high = i + 1 < length ? data[i + 1] : 0U;
        packet_half(buffer + i) = static_cast<uint16_t>(data[i] | high << 8);
    }
    packet_half(8 * n + 2) = static_cast<uint16_t>(length);
}

uint32_t packet_read(uint32_t n, uint32_t buffer, uint8_t (&data)[PACKET])
{
    uint32_t length = packet_half(8 * n + 6) & 0x3FFU;
    length = length < PACKET ? length : PACKET;
    for (uint32_t i = 0; i < length; i += 2) {
        const uint16_t half = packet_half(buffer + i);
        data[i] = static_cast<uint8_t>(half);
        if (i + 1 < length) {
            data[i + 1] = static_cast<uint8_t>(half >> 8);
        }
    }
    return length;
}

// Serial data to the host

void send_next()
{
    if (sending || configuration == 0 || (endpoint(DATA_IN) & TX_STATE) == tx(STALL)) {
        return;
    }
    uint8_t data[PACKET];
    const uint32_t length = transmit.pop(data, PACKET);
    if (length == 0 && !full_packet_last) {
        return;
    }
    full_packet_last = length == PACKET;  // an empty packet then ends the transfer
    sending = true;
    packet_write(DATA_IN, IN_BUFFER, data, length);
    endpoint_set(DATA_IN, TX_STATE, tx(VALID));
}

void transmit_clear()
{
    transmit.clear();
    sending = false;
    full_packet_last = false;
}

void data_open()
{
    transmit_clear();
    endpoint_open(DATA_IN, TYPE_BULK, tx(NAK));
    endpoint_open(NOTIFY, TYPE_INTERRUPT, tx(NAK));
    endpoint_open(DATA_OUT, TYPE_BULK, rx(VALID));
    receive_waits = false;
    requests_reset();
}

void data_close()
{
    transmit_clear();
    for (uint32_t n = DATA_IN; n < 8; n++) {
        endpoint_open(n, TYPE_BULK, 0);
    }
    requests_reset();
}

// Control endpoint

void control_arm(uint32_t rx_state, uint32_t tx_state, uint32_t finished)
{
    endpoint_set(CONTROL, RX_STATE | TX_STATE, rx(rx_state) | tx(tx_state), finished);
}

// Reception stays open while idle, so a repeated status packet is still acknowledged.
void control_idle(uint32_t finished)
{
    stage = Stage::IDLE;
    control_arm(VALID, STALL, finished);
}

void control_refuse(uint32_t finished)
{
    stage = Stage::IDLE;
    control_arm(STALL, STALL, finished);
}

void control_send_packet(uint32_t finished)
{
    const uint32_t length = remaining < PACKET ? remaining : PACKET;
    packet_write(CONTROL, CONTROL_TX, source, length);
    source += length;
    remaining -= length;
    if (length < PACKET) {
        send_empty = false;
    }
    control_arm(VALID, VALID, finished);
}

void control_send_status(uint32_t finished)
{
    stage = Stage::SEND_STATUS;
    packet_half(8 * CONTROL + 2) = 0;
    control_arm(NAK, VALID, finished);
}

void control_send(const uint8_t *data, uint32_t length, uint32_t wanted)
{
    if (wanted == 0) {
        control_send_status(RX_DONE);
        return;
    }
    stage = Stage::SEND;
    source = data;
    remaining = length < wanted ? length : wanted;
    send_empty = remaining < wanted && remaining % PACKET == 0;
    control_send_packet(RX_DONE);
}

void string_send(const String &string, uint32_t wanted)
{
    for (uint8_t &byte : reply) {
        byte = 0;
    }
    reply[0] = string.size;
    reply[1] = 3;
    for (uint32_t i = 0; i < sizeof(string.text) && string.text[i] != 0; i++) {
        reply[2 + 2 * i] = static_cast<uint8_t>(string.text[i]);
    }
    if (&string == STRINGS) {  // language list: US English
        reply[2] = 0x09;
        reply[3] = 0x04;
    }
    control_send(reply, string.size, wanted);
}

// The state bits of a data endpoint address, or 0 if there is no such endpoint.
uint32_t halt_mask(uint32_t address)
{
    return address == (0x80 | DATA_IN) || address == (0x80 | NOTIFY) ? TX_STATE
           : address == DATA_OUT                                     ? RX_STATE
                                                                     : 0;
}

bool endpoint_halt(uint32_t address, bool halt)
{
    const uint32_t mask = halt_mask(address), n = address & 7;
    if (configuration == 0 || mask == 0) {
        return false;
    }
    if (halt) {
        endpoint_set(n, mask, rx(STALL) | tx(STALL));
    } else if (mask == RX_STATE) {
        endpoint_set(n, RX_STATE | RX_TOGGLE, rx(VALID));
        requests_reset();
    } else {
        endpoint_set(n, TX_STATE | TX_TOGGLE, tx(NAK));
        if (n == DATA_IN) {
            sending = false;
            send_next();
        }
    }
    return true;
}

struct Setup {
    uint8_t type, request;
    uint16_t value, index, length;
};

bool get_descriptor(const Setup &setup)
{
    const uint32_t kind = setup.value >> 8, index = setup.value & 0xFF;
    if (kind == 1 && index == 0) {
        control_send(DEVICE_DESCRIPTOR, sizeof(DEVICE_DESCRIPTOR), setup.length);
    } else if (kind == 2) {  // stock ignores the index too
        control_send(CONFIGURATION, sizeof(CONFIGURATION), setup.length);
    } else if (kind == 3 && index < sizeof(STRINGS) / sizeof(STRINGS[0])) {
        string_send(STRINGS[index], setup.length);
    } else {
        return false;
    }
    return true;
}

// Each handler returns false for a request it does not support, which is then stalled.
bool standard_in(const Setup &setup)
{
    const uint32_t recipient = setup.type & 0x1F;
    reply[0] = reply[1] = 0;
    if (setup.request == 6 && recipient == 0) {
        return get_descriptor(setup);
    }
    if (setup.request == 8 && recipient == 0) {
        reply[0] = configuration;
        control_send(reply, 1, setup.length);
        return true;
    }
    if (setup.request == 10 && recipient == 1 && configuration != 0 && setup.index < 2) {
        control_send(reply, 1, setup.length);
        return true;
    }
    if (setup.request != 0) {
        return false;
    }
    if (recipient == 0) {
        reply[0] = 1;  // self powered
    } else if (recipient == 2 && (setup.index & 0x7F) != 0) {
        const uint32_t mask = halt_mask(setup.index);
        if (configuration == 0 || mask == 0) {
            return false;
        }
        reply[0] = (endpoint(setup.index & 7) & mask) == ((rx(STALL) | tx(STALL)) & mask);
    } else if (recipient > 2 || (recipient == 1 && setup.index >= 2)) {
        return false;
    }
    control_send(reply, 2, setup.length);
    return true;
}

// Requests without data.
bool standard_out(const Setup &setup)
{
    const uint32_t recipient = setup.type & 0x1F;
    switch (setup.request) {
    case 1:
    case 3:
        return recipient == 2 && setup.value == 0 && endpoint_halt(setup.index, setup.request == 3);
    case 5:
        if (recipient != 0 || setup.value > 127) {
            return false;
        }
        new_address = static_cast<uint8_t>(setup.value);  // takes effect after the status stage
        return true;
    case 9:
        if (recipient != 0 || setup.value > 1) {
            return false;
        }
        configuration = static_cast<uint8_t>(setup.value);
        if (configuration != 0) {
            data_open();
        } else {
            data_close();
        }
        return true;
    case 11:
        if (recipient != 1 || configuration == 0 || setup.index >= 2 || setup.value != 0) {
            return false;
        }
        // The endpoints of the interface start again with an even packet. Stock forgets this.
        return setup.index == 0 ? endpoint_halt(0x80 | NOTIFY, false)
                                : endpoint_halt(0x80 | DATA_IN, false) && endpoint_halt(DATA_OUT, false);
    default:
        return false;
    }
}

void control_setup()
{
    uint8_t raw[PACKET];
    const uint32_t length = packet_read(CONTROL, CONTROL_RX, raw);
    const Setup setup = {raw[0], raw[1], static_cast<uint16_t>(raw[2] | raw[3] << 8),
                         static_cast<uint16_t>(raw[4] | raw[5] << 8),
                         static_cast<uint16_t>(raw[6] | raw[7] << 8)};
    new_address = 0xFF;
    stage = Stage::IDLE;
    bool accepted = false;
    if (length != 8) {
        accepted = false;
    } else if (setup.type == 0xA1 && setup.request == 0x21) {
        control_send(line_coding, sizeof(line_coding), setup.length);
        return;
    } else if (setup.type == 0x21 && setup.request == 0x20 && setup.length == sizeof(line_coding)) {
        stage = Stage::RECEIVE;
        control_arm(VALID, NAK, RX_DONE | TX_DONE);
        return;
    } else if (setup.type == 0x21 && setup.request == 0x22 && setup.length == 0) {
        accepted = true;  // DTR and RTS change nothing, as in stock
    } else if ((setup.type & 0xE0) == 0x80) {
        if (standard_in(setup)) {
            return;
        }
    } else if ((setup.type & 0xE0) == 0 && setup.length == 0) {
        accepted = standard_out(setup);
    }
    if (accepted) {
        control_send_status(RX_DONE);
    } else {
        control_refuse(RX_DONE);
    }
}

void control_transfer()
{
    const uint32_t flags = endpoint(CONTROL);
    if ((flags & TX_DONE) != 0) {  // always older than a reception that is also waiting
        endpoint_set(CONTROL, 0, 0, TX_DONE);
        if (stage == Stage::SEND_STATUS) {
            if (new_address != 0xFF) {
                reg32(USB_ADDR) = 0x80U | new_address;
                new_address = 0xFF;
            }
            if ((flags & RX_DONE) == 0) {
                control_idle(0);
            }
        } else if (stage == Stage::SEND && (flags & RX_DONE) == 0) {
            if (remaining != 0 || send_empty) {
                control_send_packet(0);
            } else {
                stage = Stage::AWAIT_STATUS;
            }
        }
    }
    if ((flags & RX_DONE) == 0) {
        return;
    }
    if ((flags & IS_SETUP) != 0) {
        control_setup();
        return;
    }
    if (stage == Stage::RECEIVE) {
        uint8_t data[PACKET];
        if (packet_read(CONTROL, CONTROL_RX, data) != sizeof(line_coding)) {
            control_refuse(RX_DONE);
            return;
        }
        for (uint32_t i = 0; i < sizeof(line_coding); i++) {
            line_coding[i] = data[i];
        }
        control_send_status(RX_DONE);
        return;
    }
    control_idle(RX_DONE);  // status stage, possibly early
}

void bus_reset()
{
    counters.bus_resets++;
    configuration = 0;
    new_address = 0xFF;
    stage = Stage::IDLE;
    reg32(USB_TABLE) = 0;
    table_set(CONTROL, CONTROL_TX, CONTROL_RX, ROOM);
    table_set(DATA_IN, IN_BUFFER, 0, 0);
    table_set(NOTIFY, NOTIFY_BUFFER, 0, 0);
    table_set(DATA_OUT, 0, OUT_BUFFER, ROOM);
    data_close();
    endpoint_open(CONTROL, TYPE_CONTROL, rx(VALID) | tx(STALL));
    reg32(USB_ADDR) = 0x80;
}

void data_transfer(uint32_t n)
{
    const uint32_t flags = endpoint(n);
    if (n == DATA_OUT && (flags & RX_DONE) != 0) {
        uint8_t data[PACKET];
        const uint32_t length = packet_read(DATA_OUT, OUT_BUFFER, data);
        endpoint_set(DATA_OUT, 0, 0, RX_DONE);
        receive_waits = true;
        requests_receive(data, length);
        return;
    }
    endpoint_set(n, 0, 0, RX_DONE | TX_DONE);
    if (n == DATA_IN) {
        // Only replies to requests are ever sent here.
        reply_taken = reply_taken || (sending && (flags & TX_DONE) != 0);
        sending = false;
        send_next();
    }
}

// Every millisecond while a host is there. One serial packet per frame bounds the share of
// the processor that any traffic can take from the main loop.
void frame_start()
{
    if (receive_waits && (endpoint(DATA_OUT) & RX_STATE) == rx(NAK)) {
        endpoint_set(DATA_OUT, RX_STATE, rx(VALID));
    }
    receive_waits = false;
}

bool registers_ok()
{
    return (reg32(RCC_APB1_EN) & APB1_USB) != 0 && (reg32(RCC_CFG) & CFG_USB_DIV3) == CFG_USB_DIV3 &&
           (reg32(USB_CTRL) & 0xFFFF) == CTRL_RUN && (reg32(USB_PULL_UP) & PULL_UP_ON) != 0 &&
           (reg32(NVIC_ISER) & 1U << IRQ_USB) != 0;
}

void start()
{
    // Both data lines low until the pull-up goes on, so the host sees a new device.
    reg32(GPIOA + GPIO_SET) = 3U << (11 + 16);
    pin_mode(GPIOA, 11, PIN_OUTPUT);
    pin_mode(GPIOA, 12, PIN_OUTPUT);
    reg32(USB_PULL_UP) = reg32(USB_PULL_UP) & ~PULL_UP_ON;
    reg32(RCC_APB1_EN) = reg32(RCC_APB1_EN) & ~APB1_USB;
    reg32(RCC_CFG) = reg32(RCC_CFG) | CFG_USB_DIV3;
    reg32(RCC_APB1_EN) = reg32(RCC_APB1_EN) | APB1_USB;
    reg_touch(RCC_APB1_EN);
    reg32(USB_CTRL) = CTRL_RESET;
    delay_us(10);
    reg32(USB_CTRL) = 0;
    reg32(USB_STS) = 0;
    configuration = 0;
    stage = Stage::IDLE;
    transmit_clear();
    requests_reset();
    reg32(USB_CTRL) = CTRL_RUN;
    *reinterpret_cast<volatile uint8_t *>(NVIC_IPR + IRQ_USB) = USB_PRIORITY;
    reg32(NVIC_ISER) = 1U << IRQ_USB;
    reg32(USB_PULL_UP) = reg32(USB_PULL_UP) | PULL_UP_ON;
}

[[maybe_unused]] void first_start()
{
    tried = true;
    if (!clock_state.crystal_ok) {
        return;
    }
    const uint8_t line[7] = {0x00, 0xC2, 0x01, 0x00, 0, 0, 8};  // 115200 8N1
    for (uint32_t i = 0; i < sizeof(line); i++) {
        line_coding[i] = line[i];
    }
    requests_init();
    start();
    started = true;
}

[[maybe_unused]] void check(uint64_t now_us)
{
    if (!started || now_us < next_check_us) {
        return;
    }
    next_check_us = now_us + 20000;
    const bool good = beats != seen_beats && registers_ok();
    seen_beats = beats;
    good_checks = good ? good_checks + 1 : 0;
    bad_checks = good ? 0 : bad_checks + 1;
    serviced = good_checks >= 3 || (serviced && bad_checks < 5);
    if (bad_checks >= 50) {  // one second
        bad_checks = 0;
        counters.restarts++;
        reg32(NVIC_ISER + 0x80) = 1U << IRQ_USB;
        __asm volatile("dsb\n isb");
        start();
    }
    beat_wanted = true;
    reg32(NVIC_ISPR) = 1U << IRQ_USB;
}

}  // namespace

bool usb_serviced()
{
    return serviced;
}

const Usb_Counters &usb_counters()
{
    return counters;
}

bool usb_send(const uint8_t *data, size_t length)
{
    if (configuration == 0 || !transmit.push(data, length)) {
        counters.dropped_replies++;
        return false;
    }
    send_next();
    return true;
}

}  // namespace Siyi_A8

using namespace Siyi_A8;

#if SIYI_A8_USB_LOADER_ENTRY && !SIYI_A8_TEST_UPDATE_ENTRY

extern "C" void usb_loader_entry(uint64_t now_us)
{
    if (!tried) {
        first_start();
    }
    check(now_us);
    if (serviced) {
        usb_entry_report(now_us);
    }
    if (reply_taken) {
        usb_host_report();
    }
}

#endif

// At most four events per entry. The interrupt stays pending if there are more, and anything
// more urgent runs in between.
extern "C" void usb_irq()
{
    counters.interrupts++;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t status = reg32(USB_STS);
        if ((status & STS_RESET) != 0) {
            reg32(USB_STS) = 0xFFFF & ~STS_RESET;
            bus_reset();
        } else if ((status & STS_TRANSFER) != 0) {
            const uint32_t n = status & 7;
            if (n == CONTROL) {
                control_transfer();
            } else {
                data_transfer(n);
            }
        } else if ((status & STS_FRAME) != 0) {
            reg32(USB_STS) = 0xFFFF & ~STS_FRAME;
            frame_start();
        } else {
            break;
        }
    }
    if (beat_wanted) {
        beat_wanted = false;
        if (requests_self_test()) {
            beats = beats + 1;
        }
    }
}
