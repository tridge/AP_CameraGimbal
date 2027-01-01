#include "heater_control.h"

namespace Gimbal {

namespace {
// Fractions of full power. Not tuned on hardware, deliberately gentle.
constexpr float GAIN_PER_DEGC = 0.10f;
constexpr float INTEGRAL_PER_DEGC = 0.0002f;  // per update
}

void Heater_Control::init(const Heater_Limits &limits)
{
    limits_ = limits;
    changed_us_ = 0;
    failed_us_ = 0;
    integral_ = 0.0f;
    last_raw_ = 0;
    seen_ = false;
    state_ = Heater_State::OFF;
}

uint16_t Heater_Control::update(uint64_t now_us, uint64_t sample_us, int16_t raw, float degc,
                                bool valid)
{
    if (state_ == Heater_State::OVER_TEMPERATURE) {
        return 0;
    }
    if (!seen_ || raw != last_raw_) {
        seen_ = true;
        last_raw_ = raw;
        changed_us_ = now_us;
    }
    // Written so that NaN fails every test.
    const bool good = valid && sample_us <= now_us && now_us - sample_us <= limits_.stale_us &&
                      now_us - changed_us_ <= limits_.unchanged_us &&
                      degc >= limits_.minimum_degc;
    if (good && !(degc < limits_.absolute_degc &&
                  degc < limits_.setpoint_degc + limits_.over_setpoint_degc)) {
        state_ = Heater_State::OVER_TEMPERATURE;
        return 0;
    }
    if (!good) {
        state_ = Heater_State::SENSOR_FAILED;
        failed_us_ = now_us;
        integral_ = 0.0f;
        return 0;
    }
    if (state_ == Heater_State::SENSOR_FAILED && now_us - failed_us_ < limits_.recovery_us) {
        return 0;
    }
    state_ = Heater_State::REGULATING;
    const float error = limits_.setpoint_degc - degc;
    integral_ += INTEGRAL_PER_DEGC * error;
    integral_ = integral_ < 0.0f ? 0.0f : integral_ > 0.5f ? 0.5f : integral_;
    float power = GAIN_PER_DEGC * error + integral_;
    power = power < 0.0f ? 0.0f : power > 1.0f ? 1.0f : power;
    return static_cast<uint16_t>(power * static_cast<float>(limits_.full_scale));
}

}  // namespace Gimbal
