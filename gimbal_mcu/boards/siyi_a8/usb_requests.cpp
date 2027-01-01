// The requests answered over USB. Everything runs in the USB interrupt.
//
//   0x0A  identification, as stock. Reply: application version, loader version, hardware ID
//   0x20  update request, as stock. Payload: image size. A valid one resets into the loader
//         without a reply, and the host repeats it there
//   0x70  status, read only. Layout in gimbal_mcu/tools/a8_status.py. Stock ignores 0x70
//   0x71  measurements, read only. 0x72  encoder registers, as read once at the start
//   0xB0  build and health, for gimbal_mcu/tools/a8_update.py, which defines it
//   other requests are refused with REFUSED. Bytes that are not a request get no answer
#include <initializer_list>

#include "../../drivers/pc_link.h"
#include "board.h"
#include "boot_guard.h"
#include "registers.h"
#include "retained.h"
#include "usb.h"

extern "C" const uint8_t _build_id[20];

namespace Siyi_A8 {

namespace {

constexpr uint8_t IDENTIFY = 0x0A, UPDATE = 0x20, STATUS = 0x70, MEASURE = 0x71, ENCODERS = 0x72, BUILD = 0xB0;
constexpr uint8_t BAD_SIZE = 0xF3;       // as stock
constexpr uint8_t REFUSED = 0xEE;        // not a request of this firmware
constexpr uint8_t FLASH_FAILED = 0xE1;   // the ready word could not be cleared
// The loader's own window. A stock image may fill it, and a request does not say what will follow,
// so the installer alone checks that a replacement ends below IMAGE_END.
constexpr uint32_t IMAGE_MIN = 0x204, IMAGE_MAX = 0x7A000;
constexpr uint8_t TEST_REQUEST[] = {0xAA, 0, 2, 4, 0x55, 0, 0, 0xD0, 0x2E, 0xF0, UPDATE, 4, 2, 0, 0, 0x66};
constexpr uint32_t PAUSE_MS = 200;       // drops a request that was cut short

// The word loader 0.2.1 sends as its own version, in its code. Read from flash, so that an
// unknown loader is never reported as the tested one.
constexpr uint32_t LOADER_VERSION = 0x08002050;

// What this image is, for the installer. a8_update.py checks it against the package before it
// writes anything. tools/a8_package.py fills in the build ID after the link.
enum Kind : uint8_t { DIAGNOSTIC = 2, SIMULATION = 3, BENCH = 4 };
struct Identity_Block {
    char magic[8];
    uint8_t schema, kind, motors, zero;
    uint32_t version;
    uint8_t build_id[16];
    const void *address;
};
extern const Identity_Block identity_block;
__attribute__((section(".fwid"), used)) const Identity_Block identity_block = {
    {'A', '8', 'G', 'M', 'F', 'W', 'I', 'D'},
    1,
    SIYI_A8_TEST_UPDATE_ENTRY ? SIMULATION : SIYI_A8_MOTOR_UNLOCK ? BENCH : DIAGNOSTIC,
    SIYI_A8_MOTOR_UNLOCK,
    !SIYI_A8_USB_LOADER_ENTRY,
    FIRMWARE_VERSION,
    {},
    &identity_block};
static_assert(sizeof(Identity_Block) == 36, "identity block layout");

Gimbal::Pc_Link_Parser parser;
uint32_t last_receive;
uint16_t sequence;
uint8_t identity[12];   // hardware ID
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
    // For a single digit the stock code falls back to the number the loader always sends.
    uint32_t number = (crc & 0xFFFF) < 10 ? 31970 : crc & 0xFFFF;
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
    uint8_t data[112];
    uint8_t used;

    void put(uint32_t value, uint8_t bytes)
    {
        for (uint8_t i = 0; i < bytes && used < sizeof(data); i++) {
            data[used++] = static_cast<uint8_t>(value >> (8 * i));
        }
    }
};

uint32_t limited(uint32_t value)
{
    return value < 0xFFFF ? value : 0xFFFF;
}

void answer_status()
{
    const Sensor_Frame &frame = sensors_latest();
    const Controller_Status controller = integration_status();
    uint32_t health = 0;
    const bool flags[] = {clock_state.crystal_ok, imu_identified(), frame.imu_valid,
                          frame.encoder_valid[0], frame.encoder_valid[1], frame.encoder_valid[2],
                          board_healthy(), usb_serviced(), motor_active(), heater_output_killed(),
                          usb_proof_recorded()};
    for (uint32_t i = 0; i < sizeof(flags); i++) {
        health |= (flags[i] ? 1U : 0U) << i;
    }
    Writer out;
    out.used = 0;
    out.put(2, 1);  // layout version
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
    const Board_Health &board = board_health_latest();
    for (Status_Health part : {board.overall, board.external_link, board.camera_link, board.adc, board.usb}) {
        out.put(static_cast<uint32_t>(part), 1);
    }
    for (Port port : {PORT_EXTERNAL, PORT_CAMERA}) {
        const Port_Counters &counters = uart_counters(port);
        out.put(limited(counters.restarts), 2);
        out.put(limited(counters.line_errors), 2);
        out.put(limited(link_frames(port)), 2);
    }
    answer(STATUS, out.data, out.used);
}

void answer_measurements()
{
    // The sensor interrupt preempts this one and finishes first, so an unchanged count means
    // an unbroken copy.
    Sensor_Frame frame;
    uint32_t count;
    do {
        count = sensors_completed();
        frame = sensors_latest();
    } while (count != sensors_completed());
    const Adc_Frame &adc = adc_latest();
    const uint64_t now = time_us();
    const Tick_Timing timing = tick_timing();
    const uint64_t adc_age_ms = (now - adc.time_us) / 1000;
    const bool flags[] = {clock_state.crystal_ok, imu_identified(), frame.imu_valid, frame.encoder_valid[0],
                          frame.encoder_valid[1], frame.encoder_valid[2], adc.time_us != 0,
                          (reg32(GPIOA + GPIO_IN) >> 9 & 1) != 0};
    Writer out;
    out.used = 0;
    out.put(1, 1);  // layout version
    uint32_t bits = 0;
    for (uint32_t i = 0; i < sizeof(flags); i++) {
        bits |= (flags[i] ? 1U : 0U) << i;
    }
    out.put(bits, 1);
    out.put(imu_id(), 1);
    out.put(reg32(GPIOA + GPIO_HIGH) >> 4 & 0xF, 1);  // how PA9 is set up
    out.put(static_cast<uint32_t>(now / 1000), 4);
    out.put(tick_count(), 4);
    out.put(clock_state.tick_us, 2);
    out.put(clock_state.core_hz / 1000000, 2);
    for (uint16_t value : frame.encoder_raw) {
        out.put(value, 2);
    }
    out.put(static_cast<uint16_t>(frame.temperature_raw), 2);
    for (int16_t value : frame.accel_raw) {
        out.put(static_cast<uint16_t>(value), 2);
    }
    for (int16_t value : frame.gyro_raw) {
        out.put(static_cast<uint16_t>(value), 2);
    }
    for (uint16_t value : adc.current_raw) {
        out.put(value, 2);
    }
    out.put(adc.supply_raw, 2);
    out.put(static_cast<uint32_t>(adc.supply_v * 1000.0f), 2);
    out.put(limited(static_cast<uint32_t>(adc_age_ms)), 2);
    out.put(count, 4);
    out.put(sensors_timeouts(), 4);
    out.put(timing.tick_late_cycles, 2);
    out.put(timing.control_done_us, 2);
    out.put(timing.main_gap_us, 2);
    answer(MEASURE, out.data, out.used);
}

void answer_encoder_registers()
{
    const Encoder_Registers &registers = encoder_registers();
    Writer out;
    out.used = 0;
    out.put(1, 1);  // layout version
    out.put(registers.complete ? 1 : 0, 1);
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        out.put(registers.same[i], 4);
        for (uint8_t value : registers.value[i]) {
            out.put(value, 1);
        }
    }
    answer(ENCODERS, out.data, out.used);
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

void answer_build()
{
    Writer out;
    out.used = 0;
    out.put(1, 1);
    out.put(identity_block.kind, 1);
    out.put(identity_block.motors, 1);
    // 0 means not yet. 2: healthy, but flash does not hold the proof that USB reaches this image.
    out.put(!board_healthy() || !usb_serviced() ? 0 : usb_proof_recorded() ? 1 : 2, 1);
    out.put(FIRMWARE_VERSION, 4);
    for (uint32_t i = 0; i < 16; i++) {
        out.put(_build_id[i], 1);
    }
    out.put(unit_faults(), 4);
    answer(BUILD, out.data, out.used);
}

void answer_identify()
{
    const uint32_t loader = reg32(LOADER_VERSION);
    Writer out;
    out.used = 0;
    out.put(FIRMWARE_VERSION, 4);
    out.put(loader >> 24 == FIRMWARE_VERSION >> 24 ? loader : 0, 4);
    for (uint8_t byte : identity) {
        out.put(byte, 1);
    }
    answer(IDENTIFY, out.data, out.used);
}

void handle(const Gimbal::Pc_Link_Frame &frame)
{
    if (frame.command == IDENTIFY) {
        answer_identify();
    } else if (frame.command == STATUS && frame.length == 0) {
        answer_status();
    } else if (frame.command == MEASURE && frame.length == 0) {
        answer_measurements();
    } else if (frame.command == ENCODERS && frame.length == 0) {
        answer_encoder_registers();
    } else if (frame.command == BUILD && frame.length == 0) {
        answer_build();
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
    hardware_id(identity);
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
    Gimbal::Pc_Link_Parser scratch;
    Gimbal::Pc_Link_Frame frame{};
    scratch.reset();
    bool complete = false;
    for (uint8_t byte : TEST_REQUEST) {
        complete = scratch.feed(byte, frame);
    }
    return complete && frame.command == UPDATE && frame.length == 4 && frame.payload[0] == 4 && frame.payload[1] == 2;
}

}  // namespace Siyi_A8
