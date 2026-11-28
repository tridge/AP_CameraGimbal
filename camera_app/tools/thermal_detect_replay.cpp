#include "camera_app/thermal_detect.h"

#include <chrono>
#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
    bool benchmark = argc == 2 && std::strcmp(argv[1], "--benchmark") == 0;
    if (argc != 1 && !benchmark) {
        std::fprintf(stderr, "usage: thermal_detect_replay [--benchmark]\n");
        return 2;
    }
    static uint16_t pixels[CA_DETECT_WIDTH * CA_DETECT_HEIGHT];
    static ca_thermal_detect_scratch scratch;
    ca_thermal_detect_config config;
    for (;;) {
        size_t n = std::fread(pixels, 1, sizeof(pixels), stdin);
        if (!n && std::feof(stdin)) return 0;
        if (n != sizeof(pixels)) {
            std::fprintf(stderr, "incomplete frame or input error\n");
            return 1;
        }
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        for (auto &p : pixels) p = __builtin_bswap16(p);
#endif
        double us = 0;
        ca_thermal_detect_result production;
        if (benchmark) {
            auto start = std::chrono::steady_clock::now();
            production = ca_thermal_detect(pixels, config, scratch);
            us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count();
        }
        auto r = ca_thermal_detect(pixels, config, scratch, true);
        if (benchmark && production.detected != r.detected) {
            std::fprintf(stderr, "production and diagnostic decisions differ\n");
            return 1;
        }
        if (std::printf("%d %d %d %u %u %u %u %u %.9g %.9g %u %.9g %.9g %u %u %.3f\n",
                r.bad, r.split, r.detected, r.gap_bins, r.hot_count, r.threshold,
                r.mask_count, r.window_count, r.x, r.y, r.peak, r.otsu_dc, r.otsu_sep,
                r.otsu_count, r.otsu_window, us) < 0 || std::fflush(stdout)) return 1;
    }
}
