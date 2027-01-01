// The requests answered over USB. Everything runs in the USB interrupt.
//
//   0x0A  identification, as stock. Reply: application version, loader version, hardware ID
//   0x20  update request, as stock. Payload: image size. A valid one resets into the loader
//         without a reply, and the host repeats it there
//   0x70  status, read only. Layout in gimbal_mcu/tools/a8_status.py. Stock ignores 0x70
//   other requests are refused with REFUSED. Bytes that are not a request get no answer
#include "../../drivers/pc_link.h"
#include "board.h"
#include "boot_guard.h"
#include "registers.h"
#include "retained.h"
#include "usb.h"

extern "C" const uint8_t _build_id[20];

namespace Siyi_A8 {

namespace {

constexpr uint8_t IDENTIFY = 0x0A, UPDATE = 0x20, STATUS = 0x70;
constexpr uint8_t BAD_SIZE = 0xF3;       // as stock
constexpr uint8_t REFUSED = 0xEE;        // not a request of this firmware
constexpr uint8_t FLASH_FAILED = 0xE1;   // the ready word could not be cleared
constexpr uint32_t IMAGE_MIN = 0x204, IMAGE_MAX = 0x7A000;
constexpr uint32_t PAUSE_MS = 200;       // drops a request that was cut short

// Below every factory version, so that no host takes this for one or calls a return to
// stock a downgrade.
constexpr uint8_t VERSION[8] = {1, 0, 0, 0x73, 1, 2, 0, 0x73};  // 0.0.1, loader 0.2.1

Gimbal::Pc_Link_Parser parser;
uint32_t last_receive;
uint16_t sequence;
uint8_t identity[20];
Boot_Counts boots;

// Stock derives the ID from a CRC-32 of the chip's unique ID.
void hardware_id(uint8_t *text)
{
    uint32_t crc = 0;
    for (uint32_t i = 0; i < 12; i++) {
        crc ^= (reg32(0x1FFFF7F0 + (i & ~3U)) >> (8 * (i & 3)) & 0xFFU) << 24;
        for (uint32_t bit = 0; bit < 8; bit++) {
            crc = (crc << 1) ^ ((crc & 0x80000000) != 0 ? 0x04C11DB7U : 0U);
        }
    }
    const uint8_t model[5] = {'7', '3', '0', '2', '2'};
    uint32_t number = crc & 0xFFFF;
    for (uint32_t i = 0; i < 5; i++) {
        text[i] = model[i];
        text[9 - i] = static_cast<uint8_t>('0' + number % 10);
        number /= 10;
    }
    text[10] = text[11] = 0;
}

void answer(uint8_t command, const uint8_t *payload, uint8_t length)
{
    uint8_t frame[128];
    const size_t size = Gimbal::pc_link_reply(frame, sizeof(frame), ++sequence, command, payload, length);
    if (size != 0) {
        usb_send(frame, size);
    }
}

void answer_code(uint8_t command, uint8_t code)
{
    const uint8_t payload[2] = {code, 0};
    answer(command, payload, sizeof(payload));
}

struct Writer {
    uint8_t data[96];
    uint8_t used;

    void put(uint32_t value, uint8_t bytes)
    {
        for (uint8_t i = 0; i < bytes && used < sizeof(data); i++) {
            data[used++] = static_cast<uint8_t>(value >> (8 * i));
        }
    }
};

void answer_status()
{
    const Sensor_Frame &frame = sensors_latest();
    const Controller_Status controller = integration_status();
    uint32_t health = 0;
    const bool flags[] = {clock_state.crystal_ok, imu_identified(), frame.imu_valid,
                          frame.encoder_valid[0], frame.encoder_valid[1], frame.encoder_valid[2],
                          board_healthy(), usb_serviced(), motor_active(), heater_output_killed()};
    for (uint32_t i = 0; i < sizeof(flags); i++) {
        health |= (flags[i] ? 1U : 0U) << i;
    }
    Writer out;
    out.used = 0;
    out.put(1, 1);  // layout version
    for (uint32_t i = 0; i < 20; i++) {
        out.put(_build_id[i], 1);
    }
    out.put(boots.recorded, 2);
    out.put(boots.unfinished, 2);
    out.put(boots.crashes, 2);
    out.put(retained.guard_status, 1);
    out.put(retained.warm_boot, 1);
    out.put(retained.reset_flags, 4);
    out.put(static_cast<uint32_t>(time_us() / 1000), 4);
    out.put(health, 2);
    out.put(controller.state, 1);
    out.put(controller.config_error, 1);
    out.put(controller.fault_bits, 4);
    out.put(sensors_timeouts(), 4);
    out.put(retained.fault_count, 4);
    const bool fault = fault_recorded();  // otherwise the record is old or random
    out.put(fault ? retained.fault.cause : 0, 4);
    out.put(fault ? retained.fault.pc : 0, 4);
    out.put(fault ? retained.fault.cfsr : 0, 4);
    out.put(usb_counters().bus_resets, 2);
    out.put(usb_counters().restarts, 2);
    out.put(usb_counters().dropped_replies, 2);
    answer(STATUS, out.data, out.used);
}

// Motors first, then the only entrance to the loader. Interrupts are masked from before the
// motors stop, so control cannot drive them again. Returns only if flash refused.
void enter_loader_from_usb()
{
    uint32_t primask;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(primask));
    motor_off();
    heater_output_kill();
    for (uint32_t i = 0; i < 3000; i++) {  // outputs follow at the next carrier update
        __asm volatile("nop");
    }
    request_loader(Request_Link::USB);
    __asm volatile("msr primask, %0" : : "r"(primask));
}

void handle(const Gimbal::Pc_Link_Frame &frame)
{
    if (frame.command == IDENTIFY) {
        answer(IDENTIFY, identity, sizeof(identity));
    } else if (frame.command == STATUS && frame.length == 0) {
        answer_status();
    } else if (frame.command == UPDATE && frame.length >= 4) {
        const uint32_t size = static_cast<uint32_t>(frame.payload[0]) | static_cast<uint32_t>(frame.payload[1]) << 8 |
                              static_cast<uint32_t>(frame.payload[2]) << 16 |
                              static_cast<uint32_t>(frame.payload[3]) << 24;
        if (size < IMAGE_MIN || size > IMAGE_MAX) {
            answer_code(UPDATE, BAD_SIZE);
            return;
        }
        enter_loader_from_usb();
        answer_code(UPDATE, FLASH_FAILED);
    } else {
        answer_code(frame.command, REFUSED);
    }
}

}  // namespace

void requests_init()
{
    for (uint32_t i = 0; i < sizeof(VERSION); i++) {
        identity[i] = VERSION[i];
    }
    hardware_id(identity + sizeof(VERSION));
    boots = boot_guard_counts();
}

void requests_reset()
{
    parser.reset();
}

void requests_receive(const uint8_t *data, size_t length)
{
    const uint32_t now = tick_count();
    if (now - last_receive > PAUSE_MS * 1000 / clock_state.tick_us) {
        parser.reset();
    }
    last_receive = now;
    Gimbal::Pc_Link_Frame frame;
    for (size_t i = 0; i < length; i++) {
        if (parser.feed(data[i], frame)) {
            handle(frame);
        }
    }
}

// Runs a whole update request through the parser, up to but not including its action.
bool requests_self_test()
{
    static const uint8_t REQUEST[] = {0xAA, 0, 2, 4, 0x55, 0, 0, 0xD0, 0x2E, 0xF0, UPDATE, 4, 2, 0, 0, 0x66};
    Gimbal::Pc_Link_Parser scratch;
    Gimbal::Pc_Link_Frame frame{};
    scratch.reset();
    bool complete = false;
    for (uint8_t byte : REQUEST) {
        complete = scratch.feed(byte, frame);
    }
    return complete && frame.command == UPDATE && frame.length == 4 && frame.payload[0] == 4 && frame.payload[1] == 2;
}

}  // namespace Siyi_A8
