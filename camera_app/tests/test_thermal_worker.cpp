#include "camera_app/thermal_worker.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <thread>

static uint16_t pixels[CA_DETECT_WIDTH * CA_DETECT_HEIGHT];

static bool submit(ca_thermal_worker &w, uint64_t timestamp)
{
    return ca_thermal_worker_submit(w, pixels, CA_DETECT_WIDTH, CA_DETECT_HEIGHT,
                                    timestamp, timestamp + 1000);
}

static void wait_for(ca_thermal_worker &w, unsigned count)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (ca_thermal_worker_counters(w).completed < count) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

int main()
{
    auto *worker = ca_thermal_worker_open();
    assert(worker);
    auto &w = *worker;
    assert(!submit(w, 0));
    ca_scan_config c;
    c.enabled = true;
    assert(ca_thermal_worker_configure(w, c));
    assert(!ca_thermal_worker_submit(w, pixels, 1, 1, 0, 0));
    assert(submit(w, 0));
    wait_for(w, 1);
    assert(!submit(w, 149999)); // a quarter of an interval early is allowed, more is not
    for (unsigned i = 1; i <= 8; i++) {
        assert(submit(w, i*200000));
        wait_for(w, i+1);
    }
    // refusals at the production entry are counted there
    assert(!ca_thermal_worker_wants(w, 8*200000 + 100000));
    assert(ca_thermal_worker_wants(w, 9*200000 - 40000)); // jitter within a quarter interval
    assert(ca_thermal_worker_wants(w, 60*200000));        // after a gap
    auto counts = ca_thermal_worker_counters(w);
    assert(counts.accepted == 9 && counts.result_drops == 1 && counts.bad_frames == 9);
    assert(counts.rate_drops == 2 && counts.busy_drops == 0);
    assert(ca_thermal_worker_configure(w, c));
    ca_scan_sample sample{};
    uint64_t first_generation = 0;
    for (unsigned i = 0; i < 8; i++) {
        assert(ca_thermal_worker_poll(w, sample));
        assert(sample.mono_us == i*200000 && sample.utc_us == sample.mono_us+1000);
        assert(sample.scan.bad);
        if (!i) first_generation = sample.generation;
        assert(sample.generation == first_generation);
    }
    assert(!ca_thermal_worker_poll(w, sample));

    std::fill_n(pixels, CA_DETECT_WIDTH*CA_DETECT_HEIGHT, 18000);
    pixels[0] = pixels[1] = pixels[2] = 20000;
    assert(submit(w, 2000000));
    pixels[0] = pixels[1] = pixels[2] = 18000;
    wait_for(w, 10);
    assert(ca_thermal_worker_poll(w, sample) && sample.scan.detected);
    assert(!sample.log_otsu);
    assert(sample.scan.peak == 20000);
    assert(submit(w, 2200000));
    wait_for(w, 11);
    assert(submit(w, 2400000));
    c.enabled = false;
    assert(ca_thermal_worker_configure(w, c));
    wait_for(w, 12);
    assert(ca_thermal_worker_counters(w).result_drops == 3);
    assert(!ca_thermal_worker_poll(w, sample));
    assert(!submit(w, 2400000));
    c.enabled = true;
    c.detector.log_otsu = true;
    assert(ca_thermal_worker_configure(w, c));
    assert(submit(w, 2200000));
    wait_for(w, 13);
    assert(ca_thermal_worker_poll(w, sample));
    assert(sample.generation == first_generation+2);
    assert(sample.log_otsu);
    assert(submit(w, 2400000));
    ca_thermal_worker_close(worker);
}
