// Motor supply and nine current readings, one conversion per main-loop pass.
#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

namespace {

struct Channel {
    uint32_t base;
    uint32_t channel;
};

// Stock reading order [current_adc], then the supply on ADC2 channel 13 (gpt-motor).
constexpr Channel CHANNELS[CURRENT_COUNT + 1] = {
    {ADC1, 6}, {ADC1, 7}, {ADC1, 8}, {ADC1, 9}, {ADC1, 1},
    {ADC2, 1}, {ADC2, 2}, {ADC1, 3}, {ADC2, 4}, {ADC2, 13},
};
constexpr uint32_t START = 0x500000, DONE = 2, CALIBRATE = 4, READY = 0x20, SAMPLE_TIME = 5;

Adc_Frame frame;
uint16_t scan[CURRENT_COUNT + 1];
uint8_t position;
bool converting;
bool usable;
uint64_t started_us;

bool start_bank(uint32_t base, uint32_t trigger)
{
    reg32(base + ADC_CTRL1) = 0x50100;
    reg32(base + ADC_CTRL2) = 0xE8000 | trigger;
    reg32(base + ADC_RANK_LENGTH) = 0;
    reg32(base + ADC_CTRL2) = 0xE8001 | trigger;
    for (uint32_t i = 0; (reg32(base + ADC_READY_STS) & READY) == 0; i++) {
        if (i == 100000) {
            return false;
        }
    }
    reg32(base + ADC_CTRL2) = 0xE8001 | trigger | CALIBRATE;
    for (uint32_t i = 0; (reg32(base + ADC_CTRL2) & CALIBRATE) != 0; i++) {
        if (i == 100000) {
            return false;
        }
    }
    return true;
}

void start_conversion(const Channel &c)
{
    const uint32_t address = c.base + (c.channel < 10 ? ADC_SAMPLE2 : ADC_SAMPLE1);
    const uint32_t shift = 3 * (c.channel < 10 ? c.channel : c.channel - 10);
    reg32(address) = (reg32(address) & ~(7U << shift)) | (SAMPLE_TIME << shift);
    reg32(c.base + ADC_RANK1) = c.channel;
    reg32(c.base + ADC_STS) = reg32(c.base + ADC_STS) & ~(DONE | 0x10U);
    reg32(c.base + ADC_CTRL2) = reg32(c.base + ADC_CTRL2) | START;
}

}  // namespace

// The converter clock comes from the PLL, so there are no readings without the crystal.
void adc_init()
{
    usable = clock_state.crystal_ok && start_bank(ADC1, 0x4000) && start_bank(ADC2, 0x7000);
}

void adc_poll()
{
    if (!usable) {
        return;
    }
    const uint64_t now = time_us();
    const Channel &c = CHANNELS[position];
    if (!converting) {
        start_conversion(c);
        started_us = now;
        converting = true;
        return;
    }
    if ((reg32(c.base + ADC_STS) & DONE) == 0) {
        if (now - started_us > 3000) {
            converting = false;  // retried, and the last frame grows stale meanwhile
            position = 0;
        }
        return;
    }
    scan[position] = static_cast<uint16_t>(reg32(c.base + ADC_DAT));
    converting = false;
    if (++position <= CURRENT_COUNT) {
        return;
    }
    position = 0;
    const float volts = static_cast<float>(scan[CURRENT_COUNT]) * (3.3f / 4096.0f) * 11.0f;
    uint32_t primask;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(primask));
    for (uint8_t i = 0; i < CURRENT_COUNT; i++) {
        frame.current_raw[i] = scan[i];
    }
    frame.supply_v = frame.time_us == 0 ? volts : frame.supply_v + 0.2f * (volts - frame.supply_v);
    frame.supply_raw = scan[CURRENT_COUNT];
    frame.time_us = now;
    __asm volatile("msr primask, %0" : : "r"(primask));
}

const Adc_Frame &adc_latest()
{
    return frame;
}

}  // namespace Siyi_A8
