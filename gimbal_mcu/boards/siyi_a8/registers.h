// N32G4FR registers used by this port. Offsets and values come from the stock firmware,
// not from a compatible part. Names in [brackets] are fact IDs in the evidence files
// claude-board/board.json and claude-motor/motor.json. [log] is the register write log
// printed by claude-board/emu.py. [loader] is the factory loader's own flash code at
// 0x080006CC to 0x080007BC.
#pragma once

#include <stdint.h>

namespace Siyi_A8 {

inline volatile uint32_t &reg32(uint32_t address)
{
    return *reinterpret_cast<volatile uint32_t *>(address);
}

inline volatile uint16_t &reg16(uint32_t address)
{
    return *reinterpret_cast<volatile uint16_t *>(address);
}

// A read made only for its effect on the hardware.
inline void reg_touch(uint32_t address)
{
    const uint32_t value = reg32(address);
    __asm volatile("" : : "r"(value));
}

// Memory [vectors.base] [storage.state_page] [storage.preserve] [flash.page_size]
constexpr uint32_t APP_BASE = 0x08003800;
constexpr uint32_t STATE_PAGE = 0x0807F800;  // the loader's: word 0 is the ready word
constexpr uint32_t SETTINGS_PAGE = SIYI_A8_IMAGE_END;  // and the next one, see settings_flash.h
constexpr uint32_t MARK_PAGE = 0x0807D000;   // the boot guard's: last page of the application window
constexpr uint32_t PAGE_WORDS = 2048 / 4;
constexpr uint32_t READY_WORD = 0x55AA55AA;

// Cortex-M4 core, architectural
constexpr uint32_t SYST_CTRL = 0xE000E010, SYST_LOAD = 0xE000E014, SYST_VAL = 0xE000E018;
constexpr uint32_t NVIC_ISER = 0xE000E100, NVIC_SET_PENDING = 0xE000E200, NVIC_IPR = 0xE000E400;
constexpr uint32_t SCB_ICSR = 0xE000ED04, SCB_VTOR = 0xE000ED08, SCB_AIRCR = 0xE000ED0C;
constexpr uint32_t SCB_SHPR3 = 0xE000ED20, SCB_CPACR = 0xE000ED88;
constexpr uint32_t SCB_CFSR = 0xE000ED28, SCB_HFSR = 0xE000ED2C;
constexpr uint32_t SCB_MMFAR = 0xE000ED34, SCB_BFAR = 0xE000ED38;
constexpr uint32_t ICSR_PENDSV = 1U << 28;
constexpr uint32_t AIRCR_GROUPING = 0x05FA0500;  // [irq.priority_group]
constexpr uint32_t AIRCR_RESET = 0x05FA0504;     // [loader.request]

// Clock control [clock.*] [sysclk] [log]
constexpr uint32_t RCC_CTRL = 0x40021000, RCC_CFG = 0x40021004, RCC_AHB_EN = 0x40021014;
constexpr uint32_t RCC_APB2_EN = 0x40021018, RCC_APB1_EN = 0x4002101C, RCC_CFG2 = 0x4002102C;
constexpr uint32_t RCC_RESET_FLAGS = 0x40021024, RESET_FLAGS_CLEAR = 1U << 24;
constexpr uint32_t RESET_BY_WATCHDOG = 1U << 29, RESET_CAUSES = 0xFE000000;  // loader 0x08000B58
constexpr uint32_t HSE_ON = 1U << 16, HSE_READY = 1U << 17, PLL_ON = 1U << 24, PLL_READY = 1U << 25;
constexpr uint32_t CFG_144MHZ = 0x08052500;      // HSE x18, APB1 /4, APB2 /2
constexpr uint32_t CFG2_ADC = 0x00023804;
constexpr uint32_t AHB_DMA1 = 1U << 0, AHB_DMA2 = 1U << 1, AHB_ADC1 = 1U << 12, AHB_ADC2 = 1U << 13;
constexpr uint32_t APB2_AFIO = 1U << 0, APB2_GPIO_ABCD = 0xFU << 2;
constexpr uint32_t APB1_TIM2_3_4 = 7U, APB1_TIM4 = 4U, APB1_SPI2 = 1U << 14;
constexpr uint32_t APB1_USART3 = 1U << 18, APB1_UART5 = 1U << 20;

// Flash [clock.flash_wait_states] [loader]
constexpr uint32_t FLASH_AC = 0x40022000, FLASH_KEY = 0x40022004, FLASH_STS = 0x4002200C;
constexpr uint32_t FLASH_CTRL = 0x40022010, FLASH_ADD = 0x40022014;
constexpr uint32_t FLASH_AC_144MHZ = 0x94;
constexpr uint32_t FLASH_BUSY = 1U, FLASH_FLAGS = 0x7C;
constexpr uint32_t FLASH_PROGRAM = 1U, FLASH_PAGE_ERASE = 2U, FLASH_START = 0x40U;

// Watchdog [watchdog.app_period] [log]
constexpr uint32_t IWDG_KEY = 0x40003000, IWDG_PRESCALE = 0x40003004, IWDG_RELOAD = 0x40003008;

// GPIO configuration nibbles: 0 analog, 3 push-pull, 4 floating input, 8 pulled input,
// B alternate push-pull [gpio_mode] [log]
constexpr uint32_t GPIOA = 0x40010800, GPIOB = 0x40010C00, GPIOC = 0x40011000, GPIOD = 0x40011400;
constexpr uint32_t GPIO_LOW = 0x00, GPIO_HIGH = 0x04, GPIO_IN = 0x08, GPIO_OUT = 0x0C, GPIO_SET = 0x10;
constexpr uint32_t PIN_ANALOG = 0, PIN_OUTPUT = 3, PIN_FLOATING = 4, PIN_PULLED = 8, PIN_ALTERNATE = 0xB;

// Debug pins PB3, PB4 and PA15 become GPIO while SWD stays on [log] [roll_remap]
constexpr uint32_t AFIO_MAP = 0x40010004;
constexpr uint32_t AFIO_SWD_ONLY = 0x02000000, AFIO_TIM3_FULL = 0x00000C00;

// Timers [timer_registers] [pb6_warning] [pc9_output]
constexpr uint32_t TIM2 = 0x40000000, TIM3 = 0x40000400, TIM4 = 0x40000800;
constexpr uint32_t TIM_CTRL1 = 0x00, TIM_CTRL2 = 0x04, TIM_SMCTRL = 0x08, TIM_DINTEN = 0x0C;
constexpr uint32_t TIM_CCMOD1 = 0x18, TIM_CCMOD2 = 0x1C, TIM_CCEN = 0x20, TIM_PSC = 0x28, TIM_AR = 0x2C;
constexpr uint32_t TIM_CC1 = 0x34, TIM_CC2 = 0x38, TIM_CC3 = 0x3C, TIM_CC4 = 0x40;
constexpr uint16_t PWM_TOP = 1199;       // centre aligned
constexpr uint16_t PHASE_OFF = 600;      // [idle_ccr]
constexpr uint16_t HEATER_OFF = 1200;    // [heater.output] 0 is full on

// SPI2 and its DMA [imu.bus] [imu.dma] [encoder_bus] [log]
constexpr uint32_t SPI2_CTRL1 = 0x40003800, SPI2_CTRL2 = 0x40003804, SPI2_STS = 0x40003808;
constexpr uint32_t SPI2_DAT = 0x4000380C;
constexpr uint32_t SPI_SETUP = 0x377, SPI_RUN = 0x347;  // 281 kHz and 18 MHz at 144 MHz
constexpr uint32_t SPI_RX_READY = 1U, SPI_TX_EMPTY = 2U;
constexpr uint32_t IRQ_SPI_DMA = 14;

constexpr uint32_t DMA1 = 0x40020000;
constexpr uint32_t DMA_CLEAR = 0x04;
constexpr uint32_t DMA_CTRL = 0x00, DMA_COUNT = 0x04, DMA_PERIPHERAL = 0x08, DMA_MEMORY = 0x0C;
constexpr uint32_t dma1_channel(uint32_t channel) { return DMA1 + 0x08 + 0x14 * (channel - 1); }
constexpr uint32_t dma_flags(uint32_t channel) { return 0xFU << (4 * (channel - 1)); }
constexpr uint32_t DMA_ENABLE = 1U, DMA_DONE_IRQ = 2U, DMA_TO_PERIPHERAL = 0x10U, DMA_CIRCULAR = 0x20U;
constexpr uint32_t DMA_MEMORY_STEP = 0x80U, DMA_PRIORITY_HIGH = 0x2000U;

// Serial ports [uart.usart3] [uart.uart5]
constexpr uint32_t USART3 = 0x40004800, UART5 = 0x40005000;
constexpr uint32_t UART_STS = 0x00, UART_DAT = 0x04, UART_BAUD = 0x08, UART_CTRL1 = 0x0C;
constexpr uint32_t UART_CTRL2 = 0x10, UART_CTRL3 = 0x14;

// ADC [current_adc] and functions 0x08004A50 to 0x08004CE4
constexpr uint32_t ADC1 = 0x40020800, ADC2 = 0x40020C00;
constexpr uint32_t ADC_STS = 0x00, ADC_CTRL1 = 0x04, ADC_CTRL2 = 0x08, ADC_SAMPLE1 = 0x0C;
constexpr uint32_t ADC_SAMPLE2 = 0x10, ADC_RANK_LENGTH = 0x2C, ADC_RANK1 = 0x34, ADC_DAT = 0x4C;
constexpr uint32_t ADC_READY_STS = 0x58;

}  // namespace Siyi_A8
