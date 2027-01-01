// Unit conversions, applied once at a protocol or timer boundary.
#pragma once

#include <stdint.h>

namespace Gimbal {

constexpr float PI_F = 3.14159265358979323846f;

constexpr float radians_from_deg(float angle_deg)
{
    return angle_deg * (PI_F / 180.0f);
}

constexpr float deg_from_radians(float angle_rad)
{
    return angle_rad * (180.0f / PI_F);
}

// Largest magnitude exactly represented in both float and int16 fields below.
constexpr int16_t counts_from_scaled(float value)
{
    if (!(value > -32768.0f)) {
        return value == value ? INT16_MIN : int16_t{0};  // NaN has no nearest count
    }
    if (value >= 32767.0f) {
        return INT16_MAX;
    }
    return static_cast<int16_t>(value + (value < 0.0f ? -0.5f : 0.5f));
}

// SIYI angle and rate fields are signed tenths of a degree.
constexpr float radians_from_siyi_counts(int16_t counts)
{
    return static_cast<float>(counts) * (PI_F / 1800.0f);
}

constexpr int16_t siyi_counts_from_radians(float angle_rad)
{
    return counts_from_scaled(angle_rad * (1800.0f / PI_F));
}

// *_cd fields are signed hundredths of a degree.
constexpr float radians_from_cd(int16_t angle_cd)
{
    return static_cast<float>(angle_cd) * (PI_F / 18000.0f);
}

constexpr int16_t cd_from_radians(float angle_rad)
{
    return counts_from_scaled(angle_rad * (18000.0f / PI_F));
}

constexpr float seconds_from_us(uint32_t interval_us)
{
    return static_cast<float>(interval_us) * 1.0e-6f;
}

constexpr uint64_t us_from_ms(uint32_t timeout_ms)
{
    return static_cast<uint64_t>(timeout_ms) * 1000U;
}

}  // namespace Gimbal
