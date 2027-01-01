// Vectors, reset and the single fault path.
#include "board.h"
#include "boot_guard.h"
#include "registers.h"
#include "retained.h"

extern "C" {
extern uint32_t _stack_limit, _stack_top, _fault_stack_top;
extern uint32_t _data_start, _data_end, _data_load, _bss_start, _bss_end;
void reset_handler();
void fault_entry();
void tick_irq();
void control_irq();
void spi_dma_irq();
void usb_irq();
[[noreturn]] void startup();
[[noreturn]] void main_loop();
[[noreturn]] void fault_finish(uint32_t *frame, uint32_t exc_return, uint32_t cause);
}

namespace Siyi_A8 {

__attribute__((section(".retained"), used)) Retained retained;

using Vector = void (*)();

struct Vector_Table {
    uint32_t *stack;
    Vector entry[127];
};

// Everything not listed resets through the fault path [vectors.used].
#if SIYI_A8_USB_LOADER_ENTRY && !SIYI_A8_TEST_UPDATE_ENTRY
#define USB_VECTOR usb_irq
#else
#define USB_VECTOR fault_entry
#endif
#define F4 fault_entry, fault_entry, fault_entry, fault_entry
#define F16 F4, F4, F4, F4
__attribute__((section(".vectors"), used)) const Vector_Table vectors = {
    &_stack_top,
    {reset_handler, fault_entry, fault_entry,           // 1 to 3
     F4, F4, fault_entry, fault_entry,                  // 4 to 13
     control_irq, tick_irq,                             // 14 PendSV, 15 SysTick
     F4, F4, F4, fault_entry, fault_entry,              // IRQ 0 to 13
     spi_dma_irq, fault_entry,                          // IRQ 14, 15
     F4, USB_VECTOR, fault_entry, fault_entry, fault_entry, F4, F4,  // IRQ 16 to 31
     F16, F16, F16, F16, F16}};                         // IRQ 32 to 111

// Device family marker checked by the loader [loader.image_marker]. Bench and test
// builds carry a wrong marker, so the loader refuses to install them.
__attribute__((section(".marker"), used)) const uint8_t marker[4] = {
#if SIYI_A8_MOTOR_UNLOCK || SIYI_A8_TEST_UPDATE_ENTRY
    0, 0, 0, 0
#else
    0x2E, 0x73, 0, 0
#endif
};

void watchdog_start()
{
    reg32(IWDG_KEY) = 0x5555;
    reg32(IWDG_PRESCALE) = 4;
    reg32(IWDG_RELOAD) = 1250;  // about 2 s [watchdog.app_period]
    reg32(IWDG_KEY) = 0xAAAA;
    reg32(IWDG_KEY) = 0xCCCC;
}

// About 0.1 s, 66 to 132 ms if the oscillator runs at 60 to 30 kHz. The loop feeds every 20 ms.
void watchdog_tighten()
{
    reg32(IWDG_KEY) = 0x5555;
    reg32(IWDG_RELOAD) = 62;
    reg32(IWDG_KEY) = 0xAAAA;
}

void watchdog_feed()
{
    reg32(IWDG_KEY) = 0xAAAA;
}

constexpr uint32_t CANARY = 0x57AC4B0D;

bool stack_intact()
{
    return reg32(reinterpret_cast<uint32_t>(&_stack_limit)) == CANARY;
}

void fault_raise(uint32_t cause)
{
    register uint32_t r5 __asm("r5") = cause;
    __asm volatile(
        "cpsid i\n"
        "mov r4, sp\n"
        "mov r6, #0\n"
        "ldr sp, =_fault_stack_top\n"
        "b fault_common\n"
        : : "r"(r5) : "r4", "r6");
    __builtin_unreachable();
}

bool fault_recorded()
{
    const uint32_t *words = &retained.fault.cause;
    uint32_t check = FAULT_CHECK;
    for (uint32_t i = 0; i < sizeof(Fault_Record) / 4; i++) {
        check ^= words[i];
    }
    return retained.fault.cause != 0 && check == 0;
}

}  // namespace Siyi_A8

using namespace Siyi_A8;

extern "C" {

// The loader arrives with the stack pointer 16 bytes above its vector, interrupts masked,
// the PLL running but not selected, every APB clock off and its 5 s watchdog running.
// The stack pointer comes first. The guard runs before anything else can go wrong.
__attribute__((naked, section(".guard"))) void reset_handler()
{
    __asm volatile(
        "ldr r0, =_stack_top\n"
        "mov sp, r0\n"
        "cpsid i\n"
        "bl boot_guard\n"
        "b startup\n");
}

// Exceptions, unexpected interrupts and fault_raise() meet at fault_common. Outputs go
// off first, on a separate stack, before anything that could fault again. A second
// fault locks the core and the watchdog resets it with the outputs already off.
__attribute__((naked, section(".guard"))) void fault_entry()
{
    __asm volatile(
        "cpsid i\n"
        "mov r4, sp\n"
        "mov r6, lr\n"
        "mrs r5, ipsr\n"
        "ldr sp, =_fault_stack_top\n"
        ".global fault_common\n"
        ".thumb_func\n"
        "fault_common:\n"
        "bl fault_outputs_off\n"
        "mov r0, r4\n"
        "mov r1, r6\n"
        "mov r2, r5\n"
        "b fault_finish\n"
        ".ltorg\n");
}

__attribute__((used)) void fault_outputs_off()
{
    motor_off();
    heater_output_kill();
}

void fault_finish(uint32_t *frame, uint32_t exc_return, uint32_t cause)
{
    Fault_Record &fault = retained.fault;
    const uint32_t address = reinterpret_cast<uint32_t>(frame);
    const bool has_frame = exc_return != 0 && (address & 3) == 0 && address >= 0x20000000 &&
                           address <= reinterpret_cast<uint32_t>(&_stack_top) - 32;
    fault.cause = cause;
    fault.lr = has_frame ? frame[5] : 0;
    fault.pc = has_frame ? frame[6] : 0;
    fault.psr = has_frame ? frame[7] : 0;
    fault.sp = address;
    fault.exc_return = exc_return;
    fault.cfsr = reg32(SCB_CFSR);
    fault.hfsr = reg32(SCB_HFSR);
    fault.mmfar = reg32(SCB_MMFAR);
    fault.bfar = reg32(SCB_BFAR);
    fault.uptime_ticks = tick_count();
    fault.check = FAULT_CHECK;
    const uint32_t *words = &fault.cause;
    uint32_t check = FAULT_CHECK;
    for (uint32_t i = 0; i < sizeof(Fault_Record) / 4 - 1; i++) {
        check ^= words[i];
    }
    fault.check = check;
    retained.fault_count = retained.fault_count + 1;
    retained.ending = ENDED_BY_FAULT;
    // Compares take effect at the next carrier update, 33 us at most [pwm_frequency].
    for (uint32_t i = 0; i < 3000; i++) {
        __asm volatile("nop");
    }
    __asm volatile("dsb");
    reg32(SCB_AIRCR) = AIRCR_RESET;
    __asm volatile("dsb");
    for (;;) {  // reset is already requested, outputs are off, watchdog is not fed
    }
}

// Guard done. The watchdog starts before any code that waits for hardware.
__attribute__((noinline)) void startup()
{
    watchdog_start();
    // The loader clears the cause bits after a watchdog reset and leaves all others.
    retained.reset_flags = reg32(RCC_RESET_FLAGS);
    reg32(RCC_RESET_FLAGS) = reg32(RCC_RESET_FLAGS) | RESET_FLAGS_CLEAR;
    reg32(RCC_RESET_FLAGS) = reg32(RCC_RESET_FLAGS) & ~RESET_FLAGS_CLEAR;
    motors_latch_start();
    if (retained.warm_boot == 0) {
        retained.fault_count = 0;
        retained.fault.cause = 0;
        retained.fault.check = 0;
    }
    for (uint32_t *p = &_data_start, *from = &_data_load; p < &_data_end;) {
        *p++ = *from++;
    }
    for (uint32_t *p = &_bss_start; p < &_bss_end;) {
        *p++ = 0;
    }
    reg32(reinterpret_cast<uint32_t>(&_stack_limit)) = CANARY;
    reg32(SCB_CPACR) = 0xF00000;  // FPU
    __asm volatile("dsb\n isb");
    main_loop();
}

}  // extern "C"
