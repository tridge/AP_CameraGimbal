#include "boot.h"

extern "C" {
extern uint32_t _stack_top, _image, _data, _edata, _bss, _ebss;
[[noreturn]] void reset_handler();
void systick_handler();
}

asm(".section .vectors,\"a\"\n"
    ".word _stack_top, reset_handler\n"
    ".space 52\n"
    ".word systick_handler\n"
    ".previous");

static volatile uint32_t sentinel = 0x12345678;
static volatile uint32_t wakes;
static volatile uint32_t clock_us;
static uint32_t resets __attribute__((section(".retained")));
static uint32_t seen;
static uint32_t previous_us;
static uint64_t elapsed_us;

void systick_handler()
{
    clock_us = *reinterpret_cast<volatile uint32_t *>(Renode::CLOCK);
    wakes = wakes + 1;
}

Renode::Tick Renode::next_tick()
{
    while (wakes == seen) {
        asm volatile("wfi" ::: "memory");
    }
    const uint32_t raw_us = clock_us;
    elapsed_us += seen ? raw_us - previous_us : PERIOD_US;
    previous_us = raw_us;
    seen = wakes;
    return {seen, elapsed_us};
}

[[noreturn]] void reset_handler()
{
    const uint32_t *src = &_image;
    for (volatile uint32_t *p = &_data; p < &_edata; p++) {
        *p = *src++;
    }
    for (volatile uint32_t *p = &_bss; p < &_ebss; p++) {
        *p = 0;
    }
    bool startup = sentinel == 0x12345678 && wakes == 0;
    for (volatile uint32_t *p = &_bss; p < &_ebss; p++) {
        if (*p) {
            startup = false;
        }
    }
    sentinel = 0;
    resets = resets == 0xa5a5a5a5 ? 1 : resets + 1;
    const uint32_t cold_id = reinterpret_cast<volatile const uint32_t *>(Renode::SENSOR)[2];
    const auto timer = reinterpret_cast<volatile uint32_t *>(0xe000e010);
    timer[1] = Renode::PERIOD_US;  // Renode NVIC counts the reload value in 1 MHz periods.
    timer[2] = 0;
    timer[0] = 7;
    Renode::image_main(cold_id * 256 + resets, startup);
}
