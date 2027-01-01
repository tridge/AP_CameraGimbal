// Compile with -ffp-contract=off. Rounding follows the single-precision sequence that
// the stock firmware was observed to use, because compares are truncated.
#include "commutation.h"

#include <string.h>

namespace Gimbal {

namespace {

constexpr float COUNT_TO_RAD = 0.0015339809469878674f;  // 2 pi / 4096
constexpr float VECTOR_MAX = 5.0402679443359375f;
constexpr float HALF_SQRT3 = 0.8660253882408142f;
constexpr float COUNTS_PER_VOLT = 461.8802185058594f;  // times 4
constexpr float FOUR_CENTRES = 2400.0f;

struct Sine_Cosine {
    float sine;
    float cosine;
};

// Newlib rounds about a third of the 1024 angles differently, which moves some compares
// by one count. This is the textbook method, with the constants and operation order read
// from stock at 0x08019B90 and 0x08019778: subtract a multiple of a quarter turn in four
// parts, then use a short polynomial for each of sine and cosine. Valid from 0 to 2 pi.
Sine_Cosine sine_cosine(float angle)
{
    uint32_t quarter = 0;
    if (angle >= 0.7853981852531433f) {  // pi / 4
        constexpr float ROUND = 8388608.0f;      // 2^23 leaves no fraction bits
        const volatile float shifted = angle * 0.6366197466850281f + ROUND;
        const float turns = shifted - ROUND;
        quarter = static_cast<uint32_t>(turns);
        angle -= turns * 1.5703125f;
        angle -= turns * 0.0004837512969970703f;
        angle -= turns * 7.549533620476723e-08f;
        angle -= turns * 2.5633440682570896e-12f;
    }
    const float square = angle * angle;
    const float near_one =
        1.0f + square * (-0.49999895691871643f + square * (0.04165629297494888f + square * -0.0013597822980955243f));
    const float near_zero =
        angle + angle * ((-0.16666650772094727f + square * (0.00833197869360447f - square * 0.000194956359337084f)) * square);
    switch (quarter & 3) {
    case 0:
        return {near_zero, near_one};
    case 1:
        return {near_one, -near_zero};
    case 2:
        return {-near_zero, -near_one};
    default:
        return {-near_one, near_zero};
    }
}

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
    const Sine_Cosine trig = sine_cosine(angle);
    float alpha = 0.0f - demand_v * trig.sine;
    float beta = demand_v * trig.cosine;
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
