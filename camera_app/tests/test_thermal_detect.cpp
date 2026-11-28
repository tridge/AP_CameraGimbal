#include "camera_app/thermal_detect.h"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace {
constexpr unsigned width = CA_DETECT_WIDTH, size = width * CA_DETECT_HEIGHT;
uint16_t pixels[size];
ca_thermal_detect_scratch scratch;
using mode = ca_detect_allowance;

void background(unsigned bin = 1000)
{
    std::fill_n(pixels, size, bin << 4);
}

ca_thermal_detect_result scan(bool diagnostic = false)
{
    return ca_thermal_detect(pixels, {}, scratch, diagnostic);
}

void bad_frames()
{
    background(0);
    assert(scan(true).bad);
    background();
    auto flat = scan(true);
    assert(flat.bad && !flat.split && !flat.detected && flat.otsu_count == 0);
    pixels[0] += 63;
    assert(scan().bad);
    pixels[0]++;
    assert(!scan().bad);

    background(981);
    std::fill_n(pixels, size/2, (976 << 4) + 15);
    assert(scan().bad);
    pixels[size/2-1] = 981 << 4;
    assert(!scan().bad);
}

void allowance_boundary(mode rule, unsigned n, unsigned allowed)
{
    for (unsigned extra = 0; extra <= 1; extra++) {
        background();
        std::fill_n(pixels, n, 1040 << 4);
        std::fill_n(pixels+n, allowed+extra, 1020 << 4);
        ca_thermal_detect_config config;
        config.allowance = rule;
        auto r = ca_thermal_detect(pixels, config, scratch, true);
        assert(r.gap_bins == (extra ? 19U : 39U));
        assert(r.hot_count == n); // hotter candidate wins the equal 19-bin gaps
    }
}

void gap_limits()
{
    background();
    std::fill_n(pixels, 2, 1041 << 4);
    assert(!scan(true).split);
    std::fill_n(pixels, 16384, 1041 << 4);
    auto r = scan();
    assert(r.hot_count == 16384 && r.threshold == (1021 << 4));
    pixels[16384] = 1041 << 4;
    r = scan(true);
    assert(!r.bad && !r.split && !r.detected && r.threshold == 0 && r.mask_count == 0);

    background();
    std::fill_n(pixels, 15000, 1200 << 4);
    std::fill_n(pixels+15000, 10000, 1190 << 4);
    ca_thermal_detect_config config;
    config.allowance = mode::proportional;
    r = ca_thermal_detect(pixels, config, scratch);
    assert(r.detected && r.hot_count == 15000 && r.mask_count == 25000);
}

void spatial_rules()
{
    background();
    // Two tied windows, one ending at the bottom right corner.
    for (unsigned offset : {0U, size-33*width}) {
        unsigned left = offset ? width-33 : 0;
        pixels[offset+left] = 1033 << 4;
        pixels[offset+left+32] = 1033 << 4;
        pixels[offset+left+32*width+32] = (1033 << 4) + (offset ? 12 : 4);
    }
    pixels[16*width+16] = 1017 << 4; // exactly the midpoint
    auto r = scan();
    assert(r.detected && r.gap_bins == 32 && r.threshold == (1017 << 4));
    assert(r.mask_count == 7 && r.window_count == 4 && r.hot_count == 6);
    assert(r.x == 20 && r.y == 12 && r.peak == (1033 << 4)+4);
    pixels[16*width+16]--;
    r = scan();
    assert(r.window_count == 3 && r.mask_count == 6);
    assert(std::abs(r.x-64.f/3) < .001f && std::abs(r.y-32.f/3) < .001f);
    assert(r.peak == (1033 << 4)+4);
    pixels[0] = 1000 << 4;
    r = scan();
    assert(r.window_count == 3 && r.peak == (1033 << 4)+12);

    background();
    pixels[0] = pixels[33] = pixels[66] = 1033 << 4;
    r = scan();
    assert(r.split && !r.detected && r.window_count == 1);
    pixels[0] = pixels[1] = pixels[2] = 1032 << 4;
    pixels[33] = pixels[66] = 1000 << 4;
    r = scan();
    assert(r.split && !r.detected && r.mask_count == 0 && r.otsu_count == 0);
    r = scan(true);
    assert(!r.detected && r.window_count == 3 && r.otsu_count == 3);
    ca_thermal_detect_config config;
    config.log_otsu = true;
    r = ca_thermal_detect(pixels, config, scratch);
    assert(!r.detected && r.window_count == 0 && r.otsu_count == 3);
    config.gap_bins = 31;
    r = ca_thermal_detect(pixels, config, scratch);
    assert(r.detected && r.window_count == 3);
}

void otsu_scores()
{
    background();
    std::fill_n(pixels, 1000, 1080 << 4);
    std::fill_n(pixels+1000, 1277, 1040 << 4);
    ca_thermal_detect_config config;
    config.log_otsu = true;
    auto r = ca_thermal_detect(pixels, config, scratch);
    // Tail weights 1000, 1277, 1000: the two valid splits tie exactly.
    assert(r.otsu_count == 2277 && r.otsu_sep == 9.75f);
    assert(std::abs(r.otsu_dc-(10.f+10000.f/2277)) < .001f);
    assert(r.otsu_window == 4*33);
    std::fill_n(pixels, 3277, 1080 << 4);
    assert(scan(true).otsu_count == 0);

    background();
    pixels[0] = pixels[1] = 1200 << 4;
    pixels[2] = 1001 << 4;
    r = scan(true);
    assert(!r.split && r.otsu_count == 3 && r.otsu_window == 3);
}
}

int main()
{
    bad_frames();
    allowance_boundary(mode::fixed, 70, 6);
    allowance_boundary(mode::capped, 3, 6);
    allowance_boundary(mode::capped, 20, 20);
    allowance_boundary(mode::capped, 90, 64);
    allowance_boundary(mode::square_root, 15, 30);
    allowance_boundary(mode::fixed_then_root, 128, 6);
    allowance_boundary(mode::fixed_then_root, 129, 90);
    allowance_boundary(mode::proportional, 100, 100);
    gap_limits();
    spatial_rules();
    otsu_scores();
}
