// Unit tests: frames of a continuous texture moved by known sub-pixel amounts.
#include "opticalflow/klt.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using opticalflow::KLTParams;
using opticalflow::KLTResult;
using opticalflow::KLTStatus;
using opticalflow::KLTTracker;

namespace {

constexpr unsigned W = 768, H = 432;  // centre 60% of 1280x720

struct Blob {
    float x, y, r, v;
};

std::vector<Blob> make_blobs()
{
    std::vector<Blob> blobs;
    unsigned seed = 12345;
    auto rnd = [&seed]() {
        seed = seed * 1103515245u + 12345u;
        return float((seed >> 8) & 0xffff) / 65535.f;
    };
    for (int i = 0; i < 400; i++)
        blobs.push_back({-50 + rnd() * (W + 100), -50 + rnd() * (H + 100), 3 + rnd() * 9, (rnd() - .5f) * 140});
    return blobs;
}

// The scene, moved right by dx and down by dy.
std::vector<uint8_t> frame(float dx, float dy, unsigned width = W, unsigned height = H)
{
    static const std::vector<Blob> blobs = make_blobs();
    std::vector<uint8_t> out(size_t(width) * height);
    for (unsigned y = 0; y < height; y++) {
        for (unsigned x = 0; x < width; x++) {
            const float u = x - dx, v = y - dy;
            float value = 120 + 25 * std::sin(.11f * u + .07f * v) + 20 * std::sin(.05f * u - .13f * v + 1);
            for (const Blob &b : blobs) {
                const float ex = u - b.x, ey = v - b.y;
                const float d2 = ex * ex + ey * ey;
                if (d2 < 9 * b.r * b.r) value += b.v * std::exp(-d2 / (2 * b.r * b.r));
            }
            out[size_t(y) * width + x] = uint8_t(std::lrint(std::fmin(255.f, std::fmax(0.f, value))));
        }
    }
    return out;
}

KLTResult update(KLTTracker &t, const std::vector<uint8_t> &f, unsigned width = W, unsigned height = H)
{
    return t.update(f.data(), width, height, width);
}

void expect_flow(const KLTResult &r, float dx, float dy, float tolerance)
{
    if (r.status != KLTStatus::OK || std::fabs(r.flow_x - dx) > tolerance || std::fabs(r.flow_y - dy) > tolerance) {
        fprintf(stderr, "expected (%.3f, %.3f) +- %.3f, got status %d (%.3f, %.3f) corners %u tracked %u\n", dx, dy,
                tolerance, int(r.status), r.flow_x, r.flow_y, r.corners, r.tracked);
        exit(1);
    }
}

void test_states()
{
    KLTTracker t;
    const std::vector<uint8_t> a = frame(0, 0);
    assert(update(t, a).status == KLTStatus::ERROR);  // not initialised
    KLTParams bad;
    bad.scale = .25f;
    assert(!t.init(W, H, bad));
    bad = KLTParams();
    bad.corner_block = 4;
    assert(!t.init(W, H, bad));
    // halved, a frame must be larger than the 15 pixel window
    assert(!t.init(2, 2));
    assert(!t.init(W, 30));
    assert(t.init(32, 32));
    assert(t.init(W, H));
    assert(update(t, a).status == KLTStatus::NO_PREVIOUS);
    expect_flow(update(t, a), 0, 0, .01f);
    t.reset();
    assert(update(t, a).status == KLTStatus::NO_PREVIOUS);
    // a different size starts again
    const std::vector<uint8_t> small = frame(0, 0, 640, 360);
    assert(update(t, small, 640, 360).status == KLTStatus::NO_PREVIOUS);
    // larger than init() allowed: an error, then a fresh start
    const std::vector<uint8_t> big = frame(0, 0, W + 2, H);
    assert(update(t, big, W + 2, H).status == KLTStatus::ERROR);
    assert(update(t, a).status == KLTStatus::NO_PREVIOUS);
    assert(t.update(nullptr, W, H, W).status == KLTStatus::ERROR);
    assert(t.update(a.data(), W, H, W - 1).status == KLTStatus::ERROR);
    assert(t.update(a.data(), 30, 30, W).status == KLTStatus::ERROR);
}

void test_flat()
{
    KLTTracker t;
    assert(t.init(W, H));
    const std::vector<uint8_t> flat(size_t(W) * H, 90);
    update(t, flat);
    const KLTResult r = update(t, flat);
    assert(r.status == KLTStatus::NO_CORNERS && r.corners == 0);
}

void test_shifts()
{
    struct Case {
        float dx, dy, tolerance;
    };
    const Case cases[] = {
        {.25f, 0, .03f}, {0, -.4f, .03f}, {.7f, -.35f, .03f}, {1.6f, 2.3f, .05f},
        {-4.5f, 3.2f, .05f}, {9.f, -6.5f, .08f}, {-17.f, 12.f, .1f}, {26.f, 0, .15f},
    };
    const std::vector<uint8_t> base = frame(0, 0);
    for (const Case &c : cases) {
        KLTTracker t;
        assert(t.init(W, H));
        update(t, base);
        const KLTResult r = update(t, frame(c.dx, c.dy));
        expect_flow(r, c.dx, c.dy, c.tolerance);
        assert(r.corners == 50 && r.tracked >= 45);
    }
}

void test_full_scale_and_stride()
{
    KLTParams params;
    params.scale = 1;
    KLTTracker t;
    assert(t.init(W, H, params));
    update(t, frame(0, 0));
    expect_flow(update(t, frame(1.3f, -.8f)), 1.3f, -.8f, .05f);

    // rows of a wider buffer
    KLTTracker s;
    assert(s.init(W, H));
    const unsigned stride = W + 64;
    for (float shift : {0.f, 2.f}) {
        const std::vector<uint8_t> f = frame(shift, 0);
        std::vector<uint8_t> padded(size_t(stride) * H, 0);
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++) padded[size_t(y) * stride + x] = f[size_t(y) * W + x];
        const KLTResult r = s.update(padded.data(), W, H, stride);
        if (shift != 0) expect_flow(r, 2, 0, .05f);
    }
}

void test_odd_size()
{
    // 799 x 594 is the centre of 1332 x 990
    KLTTracker t;
    assert(t.init(799, 594));
    update(t, frame(0, 0, 799, 594), 799, 594);
    expect_flow(update(t, frame(-3.f, 1.5f, 799, 594), 799, 594), -3.f, 1.5f, .05f);
}

void report_time(unsigned width, unsigned height, const char *source)
{
    KLTTracker t;
    assert(t.init(width, height));
    const std::vector<uint8_t> a = frame(0, 0, width, height), b = frame(2.5f, -1.5f, width, height);
    update(t, a, width, height);
    const int runs = 20;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < runs; i++) update(t, i % 2 ? a : b, width, height);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    printf("klt: %.1f ms per %ux%u frame (centre of %s)\n", ms / runs, width, height, source);
}

}  // namespace

int main()
{
    test_states();
    test_flat();
    test_shifts();
    test_full_scale_and_stride();
    test_odd_size();
    report_time(1152, 648, "1920x1080");
    report_time(W, H, "1280x720");
    printf("opticalflow KLT tests passed\n");
    return 0;
}
