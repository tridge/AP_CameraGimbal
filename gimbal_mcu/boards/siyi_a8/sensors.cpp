// IMU and three absolute encoders on SPI2, read by DMA once per tick.
//
// Only the sensor interrupt touches the bus: the tick asks it to begin a round, so neither can
// cut into the other's chip selects. An encoder reply has no parity or status that we know of,
// and a lost or extra byte would shift every later angle. So each round starts with an empty
// receiver, counts every byte, and ends by reading the IMU's fixed identity. A round that
// fails any of these gives no frame at all.
// Encoder registers are never written: they hold the electrical zero of this unit
// [electrical_offset_encoder]. Only two words are ever sent to an encoder: the 0x0000 angle
// read, and at the start 0x4000 | register << 8, which stock uses to read a register
// (0x08011E00). Stock writes with 0x8000 (0x08011E58), which appears nowhere here.
#include <string.h>

#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

namespace {

struct Device {
    uint32_t port;
    uint32_t pin;
    uint32_t length;
};

// [imu.chip_select] [angle.chip_select]. First the IMU power register, which stock also
// checks before each sample (board-check item 8), then the sample, then enum Encoder, and
// last the identity.
constexpr Device DEVICES[] = {
    {GPIOC, 10, 2}, {GPIOC, 10, 15}, {GPIOB, 3, 2}, {GPIOB, 4, 2}, {GPIOB, 5, 2}, {GPIOC, 10, 2}};
constexpr uint8_t DEVICE_COUNT = 6, IDENTITY = 5;
constexpr uint8_t SAMPLE = 1, FIRST_ENCODER = 2;
constexpr uint8_t IMU_POWER = 0x4E, IMU_POWER_ON = 0x0F;
constexpr uint8_t IMU_WHO_AM_I = 0x75, IMU_ID = 0x3D;  // [imu.who_am_i]
constexpr uint8_t IDLE = 0xFF;
constexpr uint8_t STUCK_LIMIT = 20;
constexpr uint32_t IMU_STALE_US = 1000000;

constexpr uint32_t RX = dma1_channel(4), TX = dma1_channel(5);

// Command bytes are constant: IMU read from 0x1D [imu.sample_read], encoder 0x0000.
const uint8_t IMU_COMMAND[15] = {0x80 | 0x1D};
const uint8_t ENCODER_COMMAND[2] = {0, 0};
const uint8_t POWER_CHECK[2] = {0x80 | IMU_POWER, 0};
const uint8_t IDENTITY_CHECK[2] = {0x80 | IMU_WHO_AM_I, 0};
const uint8_t POWER_REPAIR[2] = {IMU_POWER, IMU_POWER_ON};

volatile uint8_t active = IDLE;  // written by the sensor interrupt only
volatile bool round_wanted;
bool intact;  // no byte too many or too few in this round
uint8_t receive[DEVICE_COUNT][16];
Sensor_Frame frames[2];
volatile uint8_t newest;
volatile uint32_t completed;  // rounds, with or without a frame
volatile uint32_t accepted;   // frames
volatile uint32_t timeouts;
volatile uint32_t rejected;
uint8_t stuck[ENCODER_COUNT];
uint8_t last_imu[14];
uint64_t imu_changed_us;
bool imu_ok;
uint8_t imu_id_read;
Encoder_Registers registers;
bool repairing;       // this round writes the power register instead of checking it

void select(const Device &device, bool on)
{
    reg32(device.port + GPIO_SET) = 1U << (device.pin + (on ? 16 : 0));
}

void deselect_all()
{
    for (const Device &device : DEVICES) {
        select(device, false);
    }
}

void transfer(uint8_t index)
{
    const Device &device = DEVICES[index];
    active = index;
    reg32(RX + DMA_CTRL) = DMA_PRIORITY_HIGH | DMA_MEMORY_STEP | DMA_DONE_IRQ;
    reg32(TX + DMA_CTRL) = DMA_PRIORITY_HIGH | DMA_MEMORY_STEP | DMA_TO_PERIPHERAL;
    reg32(RX + DMA_MEMORY) = reinterpret_cast<uint32_t>(receive[index]);
    const uint8_t *command = index == IDENTITY        ? IDENTITY_CHECK
                             : index >= FIRST_ENCODER ? ENCODER_COMMAND
                             : index == SAMPLE        ? IMU_COMMAND
                             : repairing              ? POWER_REPAIR
                                                      : POWER_CHECK;
    reg32(TX + DMA_MEMORY) = reinterpret_cast<uint32_t>(command);
    reg32(RX + DMA_COUNT) = device.length;
    reg32(TX + DMA_COUNT) = device.length;
    select(device, true);
    reg32(RX + DMA_CTRL) = DMA_PRIORITY_HIGH | DMA_MEMORY_STEP | DMA_DONE_IRQ | DMA_ENABLE;
    reg32(TX + DMA_CTRL) =
        DMA_PRIORITY_HIGH | DMA_MEMORY_STEP | DMA_TO_PERIPHERAL | DMA_ENABLE;
}

bool byte_waiting()
{
    return (reg32(SPI2_STS) & SPI_RX_READY) != 0;
}

// Cuts off an old round, if any, and starts a new one with an empty receiver.
void begin_round()
{
    reg32(RX + DMA_CTRL) = 0;
    reg32(TX + DMA_CTRL) = 0;
    reg32(DMA1 + DMA_CLEAR) = dma_flags(4) | dma_flags(5);
    if (active != IDLE) {
        // Stock waits for ever here with the last motor vector applied. This abort is
        // the bound: a transfer may never outlive one tick.
        deselect_all();
        timeouts = timeouts + 1;
    }
    reg32(SPI2_CTRL1) = SPI_RUN & ~0x40U;
    reg32(SPI2_CTRL1) = SPI_RUN;
    reg_touch(SPI2_DAT);
    receive[IDENTITY][1] = 0;
    intact = !byte_waiting();
    transfer(0);
}

int16_t big_endian(const uint8_t *p)
{
    return static_cast<int16_t>(p[0] << 8 | p[1]);
}

// False if the round cannot be trusted. The last frame then stays as it is.
bool finish()
{
    completed = completed + 1;
    if (!intact || receive[IDENTITY][1] != IMU_ID) {
        rejected = rejected + 1;
        return false;
    }
    const uint64_t now = time_us();
    Sensor_Frame &frame = frames[newest ^ 1];
    frame.time_us = now;

    // A sensor that lost its setup is switched on again, and its data waits for a good check.
    const bool powered = !repairing && (receive[0][1] & IMU_POWER_ON) == IMU_POWER_ON;
    repairing = imu_ok && !repairing && !powered;

    const uint8_t *imu = &receive[SAMPLE][1];
    if (memcmp(imu, last_imu, sizeof(last_imu)) != 0) {
        memcpy(last_imu, imu, sizeof(last_imu));
        imu_changed_us = now;
    }
    frame.imu_valid = imu_ok && powered && now - imu_changed_us < IMU_STALE_US;
    frame.temperature_raw = big_endian(imu);
    for (uint8_t i = 0; i < 3; i++) {
        frame.accel_raw[i] = big_endian(imu + 2 + 2 * i);
        frame.gyro_raw[i] = big_endian(imu + 8 + 2 * i);
    }

    uint16_t word[ENCODER_COUNT];
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        word[i] = static_cast<uint16_t>(receive[FIRST_ENCODER + i][0] << 8 |
                                        receive[FIRST_ENCODER + i][1]);
    }
    // One encoder may rest at zero. All three at once means the data line is held low.
    const bool line_low = (word[0] | word[1] | word[2]) == 0;
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        if (line_low || word[i] == 0xFFFF) {
            stuck[i] = stuck[i] < STUCK_LIMIT ? stuck[i] + 1 : STUCK_LIMIT;
        } else {
            stuck[i] = 0;
        }
        frame.encoder_raw[i] = word[i] >> 4;  // [angle.read]
        frame.encoder_valid[i] = stuck[i] < STUCK_LIMIT;
    }
    newest = newest ^ 1;
    accepted = accepted + 1;
    return true;
}

// Polled byte exchange for setup only. Returns false on timeout.
bool exchange(uint8_t out, uint8_t &in)
{
    reg32(SPI2_DAT) = out;
    for (uint32_t i = 0; i < 100000; i++) {
        if ((reg32(SPI2_STS) & SPI_RX_READY) != 0) {
            in = static_cast<uint8_t>(reg32(SPI2_DAT));
            return true;
        }
    }
    return false;
}

bool imu_access(uint8_t address, uint8_t out, uint8_t &in)
{
    select(DEVICES[0], true);
    const bool ok = exchange(address, in) && exchange(out, in);
    delay_us(2);
    select(DEVICES[0], false);
    delay_us(2);
    return ok;
}

bool imu_read(uint8_t address, uint8_t &value)
{
    return imu_access(0x80 | address, 0, value);
}

bool imu_write(uint8_t address, uint8_t value)
{
    uint8_t unused;
    return imu_access(address, value, unused);
}

bool imu_modify(uint8_t address, uint8_t clear, uint8_t set)
{
    uint8_t value;
    if (!imu_read(address, value)) {
        return false;
    }
    const uint8_t wanted = static_cast<uint8_t>((value & ~clear) | set);
    return imu_write(address, wanted) && imu_read(address, value) && value == wanted;
}

bool encoder_word(const Device &device, uint8_t high, uint8_t &value)
{
    uint8_t low;
    select(device, true);
    const bool ok = exchange(high, value) && exchange(0, low);
    delay_us(2);
    select(device, false);
    delay_us(2);
    return ok;
}

// The value comes in the high byte of the next word, as in stock. Stops at the first
// transfer that hangs, so a dead bus costs one timeout.
void encoder_registers_read()
{
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        const Device &device = DEVICES[FIRST_ENCODER + i];
        for (uint8_t r = 0; r < ENCODER_REGISTERS; r++) {
            uint8_t unused, first, second;
            const uint8_t command = static_cast<uint8_t>(0x40 | r);
            if (!encoder_word(device, command, unused) || !encoder_word(device, 0, first) ||
                !encoder_word(device, command, unused) || !encoder_word(device, 0, second)) {
                return;
            }
            registers.value[i][r] = second;
            registers.same[i] |= (first == second ? 1U : 0U) << r;
        }
    }
    registers.complete = true;
}

// [imu.setup] [imu.who_am_i]
bool imu_setup()
{
    uint8_t &id = imu_id_read;
    if (!imu_write(0x76, 0) || !imu_read(IMU_WHO_AM_I, id) || id != IMU_ID || !imu_write(0x11, 1)) {
        return false;
    }
    delay_us(100000);
    const bool ok = imu_modify(0x4C, 0x80, 0x80) && imu_modify(0x4E, 0x0C, 0x0C) &&
                    imu_modify(0x4E, 0x03, 0x03) && imu_modify(0x50, 0xFF, 0x42) &&
                    imu_modify(0x4F, 0xFF, 0x42) && imu_modify(0x52, 0xFF, 0x11) &&
                    imu_write(0x76, 0);
    delay_us(50000);
    return ok;
}

}  // namespace

void sensors_init()
{
    deselect_all();
    reg32(SPI2_CTRL2) = 0;
    reg32(SPI2_CTRL1) = SPI_SETUP;
    delay_us(400000);
    imu_ok = imu_setup();
    encoder_registers_read();

    reg32(SPI2_CTRL1) = SPI_SETUP & ~0x40U;  // disable while the divider changes
    reg32(SPI2_CTRL1) = SPI_RUN & ~0x40U;
    reg32(SPI2_CTRL2) = 3;  // DMA in both directions
    reg32(SPI2_CTRL1) = SPI_RUN;
    reg_touch(SPI2_DAT);
    reg32(RX + DMA_PERIPHERAL) = SPI2_DAT;
    reg32(TX + DMA_PERIPHERAL) = SPI2_DAT;
    reg32(DMA1 + DMA_CLEAR) = dma_flags(4) | dma_flags(5);
    *reinterpret_cast<volatile uint8_t *>(NVIC_IPR + IRQ_SPI_DMA) = 0x40;
    reg32(NVIC_ISER) = 1U << IRQ_SPI_DMA;
}

void sensors_start()
{
    round_wanted = true;
    reg32(NVIC_SET_PENDING) = 1U << IRQ_SPI_DMA;
}

bool sensors_running()
{
    return active != IDLE;
}

const Sensor_Frame &sensors_latest()
{
    return frames[newest];
}

uint32_t sensors_completed()
{
    return completed;
}

uint32_t sensors_accepted()
{
    return accepted;
}

uint32_t sensors_timeouts()
{
    return timeouts;
}

uint32_t sensors_rejected()
{
    return rejected;
}

bool imu_identified()
{
    return imu_ok;
}

uint8_t imu_id()
{
    return imu_id_read;
}

const Encoder_Registers &encoder_registers()
{
    return registers;
}

}  // namespace Siyi_A8

using namespace Siyi_A8;

extern "C" void spi_dma_irq()
{
    if (round_wanted) {
        round_wanted = false;
        begin_round();
        return;
    }
    reg32(DMA1 + DMA_CLEAR) = dma_flags(4) | dma_flags(5);
    if (active == IDLE || reg32(RX + DMA_COUNT) != 0) {
        return;  // completion of an aborted transfer
    }
    intact = intact && reg32(TX + DMA_COUNT) == 0 && !byte_waiting();
    reg32(RX + DMA_CTRL) = 0;
    reg32(TX + DMA_CTRL) = 0;
    select(DEVICES[active], false);
    if (active + 1 < DEVICE_COUNT) {
        transfer(active + 1);
        return;
    }
    active = IDLE;
    if (finish()) {
        sensors_ready_irq();
    }
}
