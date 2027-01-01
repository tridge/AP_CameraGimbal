// IMU heater on PB6, TIM4 channel 1 [heater.output] [pb6_warning].
// PWM mode 2: the pin is high while the counter is above the compare, so compare 1200 is
// off and compare 0, which is also the register's reset value, is full on.
#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

namespace {
constexpr uint32_t PIN = 6;
volatile bool killed;
[[maybe_unused]] volatile bool connected;
}

void heater_output_init()
{
    // The pin is held low as GPIO until the compare has passed its preload register.
    reg32(GPIOB + GPIO_SET) = 1U << (PIN + 16);
    pin_mode(GPIOB, PIN, PIN_OUTPUT);
    connected = false;
    killed = !SIYI_A8_HEATER || !clock_state.crystal_ok;
#if SIYI_A8_HEATER && !SIYI_A8_MOTOR_UNLOCK
    // Channel 1 alone. The motor channels of this timer stay disabled.
    reg32(TIM4 + TIM_CTRL1) = 0;
    reg32(TIM4 + TIM_SMCTRL) = 0;
    reg32(TIM4 + TIM_DINTEN) = 0;
    reg32(TIM4 + TIM_PSC) = 0;
    reg32(TIM4 + TIM_AR) = PWM_TOP;
    reg32(TIM4 + TIM_CCMOD1) = 0x78;
    reg32(TIM4 + TIM_CCMOD2) = 0;
    reg32(TIM4 + TIM_CC1) = HEATER_OFF;
    reg32(TIM4 + TIM_CCEN) = 1;
    reg32(TIM4 + TIM_CTRL1) = 0xA1;
#endif
    delay_us(200);  // six carrier periods
}

// Main loop only. The one interrupt that kills the heater is the fault path, which never
// returns here.
void heater_output_set(uint32_t on_counts)
{
    if (killed) {
        return;
    }
#if SIYI_A8_TIM4
    reg32(TIM4 + TIM_CC1) = on_counts < HEATER_OFF ? HEATER_OFF - on_counts : 0;
    if (!connected) {
        connected = true;
        pin_mode(GPIOB, PIN, PIN_ALTERNATE);
    }
#else
    (void)on_counts;
#endif
}

void heater_output_kill()
{
    killed = true;
    reg32(RCC_APB2_EN) = reg32(RCC_APB2_EN) | APB2_AFIO | APB2_GPIO_ABCD;
#if SIYI_A8_TIM4
    reg32(TIM4 + TIM_CC1) = HEATER_OFF;
#endif
    reg32(GPIOB + GPIO_SET) = 1U << (PIN + 16);
    pin_mode(GPIOB, PIN, PIN_OUTPUT);
}

bool heater_output_killed()
{
    return killed;
}

}  // namespace Siyi_A8
