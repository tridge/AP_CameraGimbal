#pragma once

#include <stdint.h>

constexpr unsigned CA_DETECT_WIDTH = 640;
constexpr unsigned CA_DETECT_HEIGHT = 512;

enum class ca_detect_allowance : uint8_t { fixed, capped, square_root, fixed_then_root, proportional };

struct ca_thermal_detect_config {
    unsigned gap_bins = 32;
    ca_detect_allowance allowance = ca_detect_allowance::capped;
    bool log_otsu = false;
};

struct ca_thermal_detect_scratch {
    uint32_t histogram[4096];
    uint16_t occupied[4096];
    uint32_t cumulative[4096];
    uint16_t columns[CA_DETECT_WIDTH];
};

struct ca_thermal_detect_result {
    bool bad = false, split = false, detected = false;
    unsigned gap_bins = 0, hot_count = 0, threshold = 0;
    unsigned mask_count = 0, window_count = 0;
    float x = -1, y = -1;
    uint16_t peak = 0;
    float otsu_dc = 0, otsu_sep = 0; // degrees Celsius
    unsigned otsu_count = 0, otsu_window = 0;
};

// One complete row-major 640x512 frame in host-order Kelvin x 64.
ca_thermal_detect_result ca_thermal_detect(const uint16_t *pixels,
    const ca_thermal_detect_config &config, ca_thermal_detect_scratch &scratch,
    bool diagnostic = false);
