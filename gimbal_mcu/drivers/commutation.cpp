// Compile with -ffp-contract=off. Rounding follows the single-precision sequence that
// the stock firmware was observed to use, because compares are truncated.
#include "commutation.h"

#include <math.h>
#include <string.h>

namespace Gimbal {

namespace {

constexpr float COUNT_TO_RAD = 0.0015339809469878674f;  // 2 pi / 4096
constexpr float VECTOR_MAX = 5.0402679443359375f;
constexpr float HALF_SQRT3 = 0.8660253882408142f;
constexpr float COUNTS_PER_VOLT = 461.8802185058594f;  // times 4
constexpr float FOUR_CENTRES = 2400.0f;

// Two refinements of the well-known reciprocal square root estimate.
float magnitude(float square)
{
    int32_t bits;
    memcpy(&bits, &square, sizeof(bits));
    bits = 0x5F3759DF - (bits >> 1);
    float r;
    memcpy(&r, &bits, sizeof(r));
    const float half = square * 0.5f;
    r = (1.5f - half * r * r) * r;
    r = (1.5f - half * r * r) * r;
    return square * r;
}

uint16_t compare(float four_counts)
{
    return static_cast<uint16_t>(four_counts / 4.0f);
}

}  // namespace

Phase_Compares commutate(uint16_t encoder, float demand_v)
{
    // Four electrical turns per encoder turn, falling as the count rises.
    const uint32_t electrical = (4U * (4095U - (encoder & 4095U))) & 4095U;
    const float angle = static_cast<float>(electrical) * COUNT_TO_RAD;
    float alpha = 0.0f - demand_v * sinf(angle);
    float beta = demand_v * cosf(angle);
    const float size = magnitude(alpha * alpha + beta * beta);
    if (size > VECTOR_MAX) {
        alpha = alpha * VECTOR_MAX / size;
        beta = beta * VECTOR_MAX / size;
    }

    // Projections whose signs select the sector.
    const float along = alpha * HALF_SQRT3;
    const float across = beta * -0.5f;
    const float x = beta;
    const float y = along + across;
    const float z = -along + across;

    // In each sector two active vectors last for first and second. One phase switches
    // for both, one for the first only and one for neither. A larger compare means a
    // lower phase voltage, because the timers run PWM mode 2 [pwm_polarity].
    struct Times {
        uint16_t both, one, none;
    };
    const auto times = [](float first, float second) -> Times {
        first *= COUNTS_PER_VOLT;
        second *= COUNTS_PER_VOLT;
        return {compare(FOUR_CENTRES - first - second), compare(first + FOUR_CENTRES - second),
                compare(first + FOUR_CENTRES + second)};
    };
    Times t;
    switch ((x > 0.0f ? 1 : 0) | (y > 0.0f ? 2 : 0) | (z > 0.0f ? 4 : 0)) {
    case 1:
        t = times(-y, -z);
        return {t.one, t.both, t.none};
    case 2:
        t = times(-z, -x);
        return {t.both, t.none, t.one};
    case 3:
        t = times(y, x);
        return {t.both, t.one, t.none};
    case 4:
        t = times(-x, -y);
        return {t.none, t.one, t.both};
    case 5:
        t = times(x, z);
        return {t.none, t.both, t.one};
    case 6:
        t = times(z, y);
        return {t.one, t.none, t.both};
    default:
        return {600, 600, 600};
    }
}

}  // namespace Gimbal
