// System clock, monotonic time and pins.
#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

Clock_State clock_state;

namespace {

volatile uint32_t ticks;
volatile uint64_t base_us;  // written by the tick only, just after ticks

bool wait_for(uint32_t address, uint32_t mask, uint32_t value)
{
    for (uint32_t i = 0; i < 0x10000; i++) {
        if ((reg32(address) & mask) == value) {
            return true;
        }
    }
    return false;
}

bool start_144mhz()
{
    reg32(RCC_CTRL) = reg32(RCC_CTRL) | HSE_ON;
    if (!wait_for(RCC_CTRL, HSE_READY, HSE_READY)) {
        return false;
    }
    reg32(FLASH_AC) = FLASH_AC_144MHZ;
    reg32(RCC_CFG2) = CFG2_ADC;
    reg32(RCC_CFG) = CFG_144MHZ;
    reg32(RCC_CTRL) = reg32(RCC_CTRL) | PLL_ON;
    if (!wait_for(RCC_CTRL, PLL_READY, PLL_READY)) {
        return false;
    }
    reg32(RCC_CFG) = CFG_144MHZ | 2;
    return wait_for(RCC_CFG, 0xC, 0x8);
}

}  // namespace

// The internal oscillator stays on throughout: flash programming was only ever seen
// with it running. A crystal that fails later stops the core, and the watchdog, which
// has its own oscillator, resets into the fallback.
void clock_init()
{
    // The loader hands over with the PLL possibly on but not selected.
    reg32(RCC_CFG) = 0;
    wait_for(RCC_CFG, 0xC, 0);
    reg32(RCC_CTRL) = reg32(RCC_CTRL) & ~PLL_ON;
    wait_for(RCC_CTRL, PLL_READY, 0);

    if (start_144mhz()) {
        clock_state = {true, 144000000, 36000000, 250};
    } else {
        reg32(RCC_CFG) = 0;
        wait_for(RCC_CFG, 0xC, 0);
        reg32(RCC_CTRL) = reg32(RCC_CTRL) & ~(PLL_ON | HSE_ON);
        clock_state = {false, 8000000, 8000000, 1000};
    }
    reg32(SCB_AIRCR) = AIRCR_GROUPING;
    reg32(RCC_AHB_EN) = reg32(RCC_AHB_EN) | AHB_DMA1 | AHB_DMA2 | AHB_ADC1 | AHB_ADC2;
    reg32(RCC_APB2_EN) = reg32(RCC_APB2_EN) | APB2_AFIO | APB2_GPIO_ABCD;
    reg32(RCC_APB1_EN) = reg32(RCC_APB1_EN) | (SIYI_A8_TIM4 ? APB1_TIM4 : 0U) | APB1_SPI2 | APB1_USART3 | APB1_UART5;
    reg_touch(RCC_APB1_EN);
}

// Priorities: tick highest so that it supervises the rest, then SPI, control, and USB lowest.
void tick_start()
{
    reg32(SCB_SHPR3) = (CONTROL_PRIORITY << 16) | (0x00U << 24);
    reg32(SYST_LOAD) = clock_state.core_hz / 1000000 * clock_state.tick_us - 1;
    reg32(SYST_VAL) = 0;
    reg32(SYST_CTRL) = 7;
}

void tick_advance()
{
    ticks = ticks + 1;
    base_us = base_us + clock_state.tick_us;
}

uint32_t tick_count()
{
    return ticks;
}

uint64_t time_us()
{
    uint32_t seen, remaining;
    uint64_t now;
    do {  // again if the tick ran in between
        seen = ticks;
        now = base_us;
        remaining = reg32(SYST_VAL);
        if ((reg32(SCB_ICSR) & (1U << 26)) != 0) {  // rolled over, not yet counted
            now += clock_state.tick_us;
            remaining = reg32(SYST_VAL);
        }
    } while (seen != ticks);
    const uint32_t load = reg32(SYST_LOAD);
    return now + (load - remaining) / (clock_state.core_hz / 1000000);
}

// Works before the tick interrupt is enabled.
void delay_us(uint32_t us)
{
    // At least four cycles per pass on a Cortex-M4, so this never returns early.
    for (uint32_t i = clock_state.core_hz / 4000000 * us + 1; i != 0; i--) {
        __asm volatile("nop\n nop");
    }
}

void pin_mode(uint32_t port, uint32_t pin, uint32_t mode)
{
    const uint32_t address = port + (pin < 8 ? 0 : 4);
    const uint32_t shift = 4 * (pin & 7);
    reg32(address) = (reg32(address) & ~(0xFU << shift)) | (mode << shift);
}

void pins_init()
{
    // Motor pins are left alone here. PA8 and PC9 have unknown functions and stay inputs.
    reg32(AFIO_MAP) = AFIO_SWD_ONLY;
    pin_mode(GPIOA, 15, PIN_OUTPUT);  // LED_R [gpio.other]
    pin_mode(GPIOB, 12, PIN_OUTPUT);  // LED_G

    // Selects idle high before they become outputs [angle.chip_select] [imu.chip_select]
    reg32(GPIOB + GPIO_SET) = 7U << 3;
    reg32(GPIOC + GPIO_SET) = 1U << 10;
    for (uint32_t pin = 3; pin <= 5; pin++) {
        pin_mode(GPIOB, pin, PIN_OUTPUT);
    }
    pin_mode(GPIOC, 10, PIN_OUTPUT);
    pin_mode(GPIOB, 13, PIN_ALTERNATE);
    pin_mode(GPIOB, 14, PIN_FLOATING);
    pin_mode(GPIOB, 15, PIN_ALTERNATE);

    pin_mode(GPIOB, 10, PIN_ALTERNATE);  // USART3
    reg32(GPIOB + GPIO_SET) = 1U << 11;
    pin_mode(GPIOB, 11, PIN_PULLED);
    pin_mode(GPIOC, 12, PIN_ALTERNATE);  // UART5
    reg32(GPIOD + GPIO_SET) = 1U << 2;
    pin_mode(GPIOD, 2, PIN_PULLED);

    for (uint32_t pin = 0; pin < 4; pin++) {  // [current_adc_pins]
        pin_mode(GPIOC, pin, PIN_ANALOG);
    }
    pin_mode(GPIOA, 0, PIN_ANALOG);
    for (uint32_t pin = 4; pin < 8; pin++) {
        pin_mode(GPIOA, pin, PIN_ANALOG);
    }
    pin_mode(GPIOB, 2, PIN_ANALOG);
}

void leds_set(bool red, bool green)
{
    reg32(GPIOA + GPIO_SET) = red ? 1U << 15 : 1U << 31;
    reg32(GPIOB + GPIO_SET) = green ? 1U << 12 : 1U << 28;
}

}  // namespace Siyi_A8
