#include "camera_app/thermal_detect.h"

#include <algorithm>
#include <cstring>

namespace {
constexpr unsigned width = CA_DETECT_WIDTH, height = CA_DETECT_HEIGHT;
constexpr unsigned window = 33, hot_limit = 16384, tail = 3277;

unsigned allowance(unsigned n, ca_detect_allowance mode)
{
    switch (mode) {
    case ca_detect_allowance::fixed: return 6;
    case ca_detect_allowance::capped: return std::max(6U, std::min(n, 64U));
    case ca_detect_allowance::proportional: return std::max(6U, n);
    case ca_detect_allowance::fixed_then_root:
        if (n <= 128) return 6;
        break;
    case ca_detect_allowance::square_root: break;
    }
    unsigned root = 0;
    for (unsigned bit = 1024; bit; bit >>= 1) {
        unsigned next = root | bit;
        if (next * next <= 64*n) root = next;
    }
    return std::max(6U, root);
}

void gap_walk(const ca_thermal_detect_scratch &s, unsigned bins, ca_detect_allowance mode,
              ca_thermal_detect_result &r)
{
    unsigned j = 1;
    for (unsigned i = 0; i+1 < bins; i++) {
        unsigned n = s.cumulative[i];
        if (n > hot_limit) break;
        if (n < 3) continue;
        unsigned limit = n + allowance(n, mode);
        j = std::max(j, i+1);
        while (j+1 < bins && s.cumulative[j] <= limit) j++;
        unsigned hi = s.occupied[i], lo = s.occupied[j];
        unsigned gap = hi-lo-1;
        if (gap > r.gap_bins) {
            r.split = true;
            r.gap_bins = gap;
            r.hot_count = n;
            r.threshold = ((lo+hi+1)/2) << 4;
        }
    }
}

struct window_result {
    unsigned total = 0, best = 0, left = 0, top = 0;
};

window_result best_window(const uint16_t *pixels, unsigned threshold, uint16_t *columns)
{
    std::fill_n(columns, width, 0);
    window_result r;
    for (unsigned y = 0; y < height; y++) {
        const uint16_t *row = pixels + y*width;
        unsigned added = 0;
        if (y >= window) {
            const uint16_t *old = row - window*width;
            for (unsigned x = 0; x < width; x++) {
                unsigned hit = row[x] >= threshold;
                columns[x] += hit - (old[x] >= threshold);
                added += hit;
            }
        } else {
            for (unsigned x = 0; x < width; x++) {
                unsigned hit = row[x] >= threshold;
                columns[x] += hit;
                added += hit;
            }
        }
        r.total += added;
        if (y+1 < window) continue;
        unsigned sum = 0;
        for (unsigned x = 0; x < window; x++) sum += columns[x];
        for (unsigned left = 0; ; left++) {
            if (sum > r.best) {
                r.best = sum;
                r.left = left;
                r.top = y+1-window;
            }
            if (left+window == width) break;
            sum += columns[left+window] - columns[left];
        }
    }
    return r;
}

void spatial(const uint16_t *pixels, ca_thermal_detect_scratch &s, ca_thermal_detect_result &r)
{
    auto w = best_window(pixels, r.threshold, s.columns);
    r.mask_count = w.total;
    r.window_count = w.best;
    unsigned sx = 0, sy = 0;
    for (unsigned y = w.top; y < w.top+window; y++) {
        for (unsigned x = w.left; x < w.left+window; x++) {
            uint16_t p = pixels[y*width+x];
            if (p >= r.threshold) {
                sx += x;
                sy += y;
                r.peak = std::max(r.peak, p);
            }
        }
    }
    r.x = float(sx)/w.best;
    r.y = float(sy)/w.best;
}

void otsu(const uint16_t *pixels, ca_thermal_detect_scratch &s, ca_thermal_detect_result &r)
{
    unsigned cut = 0;
    double moment = 0;
    while (s.cumulative[cut] < tail) {
        unsigned b = s.occupied[cut++];
        moment += double(b)*s.histogram[b];
    }
    // Work relative to the cutoff bin. Its partial weight contributes zero.
    unsigned base = s.occupied[cut];
    if (cut == 0) return;
    moment -= double(base)*s.cumulative[cut-1];
    double lower_moment = 0, best = -1;
    unsigned threshold = 0;
    for (unsigned i = cut; i > 0; i--) {
        unsigned b = s.occupied[i], upper = s.cumulative[i-1], lower = tail-upper;
        lower_moment += double(b-base)*s.histogram[b];
        if (upper < 3) break;
        double delta = moment*lower - lower_moment*tail;
        double score = delta*delta/(lower*upper);
        if (score > best) {
            best = score;
            r.otsu_dc = float(0.25*((moment-lower_moment)/upper - lower_moment/lower));
            r.otsu_count = upper;
            r.otsu_sep = (s.occupied[i-1]-b-1)*0.25f;
            threshold = (b+1) << 4;
        }
    }
    if (threshold) r.otsu_window = best_window(pixels, threshold, s.columns).best;
}
}

ca_thermal_detect_result ca_thermal_detect(const uint16_t *pixels,
    const ca_thermal_detect_config &config, ca_thermal_detect_scratch &s, bool diagnostic)
{
    ca_thermal_detect_result r;
    std::memset(s.histogram, 0, sizeof(s.histogram));
    uint16_t minimum = UINT16_MAX, maximum = 0;
    for (unsigned i = 0; i < width*height; i++) {
        uint16_t p = pixels[i];
        s.histogram[p >> 4]++;
        minimum = std::min(minimum, p);
        maximum = std::max(maximum, p);
    }
    unsigned bins = 0, count = 0;
    for (int b = maximum >> 4; b >= (minimum >> 4); b--) {
        if (!s.histogram[b]) continue;
        count += s.histogram[b];
        s.occupied[bins] = b;
        s.cumulative[bins++] = count;
        // First descending cumulative count strictly over half contains p50.
        if (count > width*height/2 && count-s.histogram[b] <= width*height/2)
            r.bad = b*25 < 24415; // bin lower edge below -29 C in centikelvin
    }
    r.bad = r.bad || maximum == 0 || maximum-minimum < 64;
    if (r.bad) return r;
    gap_walk(s, bins, config.allowance, r);
    if (r.split && (diagnostic || r.gap_bins >= config.gap_bins)) {
        spatial(pixels, s, r);
        r.detected = r.gap_bins >= config.gap_bins && r.window_count >= 3;
    }
    if (diagnostic || config.log_otsu) otsu(pixels, s, r);
    return r;
}
