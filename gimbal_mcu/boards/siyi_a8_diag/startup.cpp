#include "controller_adapter.h"
#include "uart.h"

using namespace Diagnostic;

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
static Controller controller;
static Uart link;

void systick_handler()
{
    clock_us = *reinterpret_cast<volatile uint32_t *>(Board::clock);
    wakes++;
}

struct Snapshot {
    uint32_t epoch, tick, now_us, age_us, valid_axes;
    State state;
    uint32_t faults, checks, enabled_axes;
    float torque_nm[3];
    uint32_t lease;
    float integral;
    uint32_t steps, prefix, checksum, timeout, destination, overflow, rejected, opcode, clears, startup;
};
static_assert(sizeof(Snapshot) == 96);

[[noreturn]] void reset_handler()
{
    const uint32_t *src = &_image;
    for (volatile uint32_t *p = &_data; p < &_edata; p++) {
        *p = *src++;
    }
    for (volatile uint32_t *p = &_bss; p < &_ebss; p++) {
        *p = 0;
    }
    uint32_t startup = sentinel == 0x12345678 && wakes == 0;
    for (volatile uint32_t *p = &_bss; p < &_ebss; p++) {
        if (*p) {
            startup = 0;
        }
    }
    sentinel = 0;
    const auto sensor = reinterpret_cast<volatile const uint32_t *>(Board::sensor);
    resets = resets == 0xa5a5a5a5 ? 1 : resets + 1;
    const uint32_t epoch = sensor[2] * 256 + resets;
    link.init();
    auto timer = reinterpret_cast<volatile uint32_t *>(0xe000e010);
    timer[1] = Board::period_us; // Renode NVIC counts the reload value in 1 MHz periods.
    timer[2] = 0;
    timer[0] = 7;

    uint32_t seen = 0;
    uint32_t previous_us = 0;
    uint64_t now_us = 0;
    for (;;) {
        asm volatile("wfi" ::: "memory");
        const uint32_t tick = wakes;
        if (tick == seen) {
            continue;
        }
        const uint32_t raw_us = clock_us;
        now_us += seen ? raw_us - previous_us : Board::period_us;
        previous_us = raw_us;
        seen = tick;
        const bool clear = link.poll(now_us) && controller.state == State::FAULT;
        const uint32_t age_us = sensor[0];
        const Sample sample{age_us <= now_us ? now_us - age_us : UINT64_MAX, sensor[1], {}, {}};
        Output requested = Inhibited_Drive::inhibit();
        controller.step(now_us, sample, nullptr, requested);
        if (clear && requested.faults && age_us <= Board::max_age_us &&
            age_us <= now_us && sample.valid_axes == Board::required_axes) {
            controller.clear();
        }
        // Never expose an actuator path. Report raw requests so the harness
        // also detects a controller that tries to move despite the hard inhibit.
        Inhibited_Drive::apply(requested);
        const Snapshot snapshot{
            epoch, tick, uint32_t(now_us), age_us, sample.valid_axes,
            controller.state, controller.faults, controller.checks, requested.enabled_axes,
            {requested.torque_nm[0], requested.torque_nm[1], requested.torque_nm[2]},
            controller.lease, controller.integral, controller.steps, link.prefix,
            link.checksum, link.timeout, link.destination, link.overflow, link.rejected,
            link.opcode, controller.clears, startup};
        asm volatile("" ::: "memory");
        *reinterpret_cast<const Snapshot *volatile *>(Board::trace) = &snapshot;
        asm volatile("" ::: "memory");
    }
}
