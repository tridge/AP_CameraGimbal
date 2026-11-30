#pragma once
#include <cmath>
#include <cstdint>

// The C11 crops a 2560 x 1440 YUV image in 80 steps before the live encoder.
struct C11Zoom {
    uint32_t step;
    static C11Zoom from_ratio(float ratio)
    {
        return {static_cast<uint32_t>(std::lround((1.0f - 1.0f / ratio) * 2560 / 28))};
    }
    uint32_t x() const { return 14 * step; }
    uint32_t y() const { return 8 * step; }
    uint32_t width() const { return 2560 - 2 * x(); }
    uint32_t height() const { return 1440 - 2 * y(); }
    float ratio() const { return 2560.0f / width(); }
};
