#include "camera_app/thermal_worker.h"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <pthread.h>
#include <time.h>

struct ca_thermal_worker {
    std::mutex lock;
    std::condition_variable wake;
    pthread_t thread;
    bool stop = false, ready = false, reserved = false;
    ca_scan_config config;
    uint64_t generation = 0, last_us = 0;
    bool have_last = false;
    uint16_t pixels[CA_DETECT_WIDTH * CA_DETECT_HEIGHT];
    ca_thermal_detect_scratch scratch;
    ca_scan_sample input{};
    ca_thermal_detect_config input_config;

    static constexpr unsigned capacity = 8;
    ca_scan_sample queue[capacity];
    std::atomic<unsigned> read_index{0}, write_index{0};
    std::atomic<uint32_t> accepted{0}, busy{0}, rate{0}, completed{0}, bad{0}, dropped{0};
};

// Scans follow a schedule, so frame jitter at the requested rate does not halve it.
static bool scan_due(const ca_thermal_worker &w, uint64_t mono_us)
{
    const uint64_t interval = (1000000 + w.config.rate_hz - 1) / w.config.rate_hz;
    return !w.have_last || mono_us + interval/4 >= w.last_us + interval;
}

static uint64_t monotonic_us()
{
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec)*1000000 + now.tv_nsec/1000;
}

static void *run_scans(void *opaque)
{
    auto &w = *static_cast<ca_thermal_worker *>(opaque);
    std::unique_lock<std::mutex> guard(w.lock);
    for (;;) {
        w.wake.wait(guard, [&] { return w.ready || w.stop; });
        if (w.stop) return nullptr;
        auto sample = w.input;
        auto config = w.input_config;
        w.ready = false;
        guard.unlock();
        uint64_t start = monotonic_us();
        sample.scan = ca_thermal_detect(w.pixels, config, w.scratch);
        sample.log_otsu = config.log_otsu;
        sample.scan_us = monotonic_us() - start;
        guard.lock();
        if (sample.generation == w.generation) {
            const unsigned index = w.write_index.load(std::memory_order_relaxed);
            if (index - w.read_index.load(std::memory_order_acquire) == w.capacity) {
                ++w.dropped;
            } else {
                w.queue[index % w.capacity] = sample;
                w.write_index.store(index + 1, std::memory_order_release);
            }
        } else {
            ++w.dropped;
        }
        if (sample.scan.bad) ++w.bad;
        w.reserved = false;
        ++w.completed;
    }
}

ca_thermal_worker *ca_thermal_worker_open()
{
    auto *worker = new(std::nothrow) ca_thermal_worker;
    if (worker && pthread_create(&worker->thread, nullptr, run_scans, worker)) {
        delete worker;
        return nullptr;
    }
    return worker;
}

void ca_thermal_worker_close(ca_thermal_worker *w)
{
    if (!w) return;
    {
        std::lock_guard<std::mutex> guard(w->lock);
        w->stop = true;
    }
    w->wake.notify_one();
    pthread_join(w->thread, nullptr);
    delete w;
}

bool ca_thermal_worker_configure(ca_thermal_worker &w, const ca_scan_config &c)
{
    if (!c.rate_hz || c.rate_hz > 25 || c.detector.gap_bins < 4 || c.detector.gap_bins > 200 ||
        c.detector.allowance > ca_detect_allowance::proportional) return false;
    std::lock_guard<std::mutex> guard(w.lock);
    const auto &old = w.config;
    if (old.enabled == c.enabled && old.rate_hz == c.rate_hz &&
        old.detector.gap_bins == c.detector.gap_bins &&
        old.detector.allowance == c.detector.allowance &&
        old.detector.log_otsu == c.detector.log_otsu) return true;
    w.config = c;
    ++w.generation;
    w.have_last = false;
    const unsigned end = w.write_index.load(std::memory_order_relaxed);
    w.dropped += end - w.read_index.exchange(end, std::memory_order_release);
    return true;
}

bool ca_thermal_worker_submit(ca_thermal_worker &w, const uint16_t *pixels,
    unsigned width, unsigned height, uint64_t mono_us, uint64_t utc_us, const ca_scan_context *context)
{
    if (!pixels || width != CA_DETECT_WIDTH || height != CA_DETECT_HEIGHT) return false;
    std::unique_lock<std::mutex> guard(w.lock);
    if (!w.config.enabled) return false;
    if (w.reserved) {
        ++w.busy;
        return false;
    }
    if (!scan_due(w, mono_us)) {
        ++w.rate;
        return false;
    }
    const uint64_t interval = (1000000 + w.config.rate_hz - 1) / w.config.rate_hz;
    w.reserved = true;
    // last_us is the schedule slot; resynchronise after a gap
    w.last_us = w.have_last && mono_us < w.last_us + 2*interval ? w.last_us + interval : mono_us;
    w.have_last = true;
    w.input.generation = w.generation;
    w.input.mono_us = mono_us;
    w.input.utc_us = utc_us;
    w.input.context = context ? *context : ca_scan_context{};
    w.input_config = w.config.detector;
    guard.unlock();
    std::memcpy(w.pixels, pixels, sizeof(w.pixels));
    guard.lock();
    ++w.accepted;
    w.ready = true;
    guard.unlock();
    w.wake.notify_one();
    return true;
}

bool ca_thermal_worker_wants(ca_thermal_worker &w, uint64_t mono_us)
{
    std::lock_guard<std::mutex> guard(w.lock);
    if (!w.config.enabled) return false;
    // count here: a frame refused now never reaches submit
    if (w.reserved) {
        ++w.busy;
        return false;
    }
    if (!scan_due(w, mono_us)) {
        ++w.rate;
        return false;
    }
    return true;
}

bool ca_thermal_worker_poll(ca_thermal_worker &w, ca_scan_sample &sample)
{
    const unsigned index = w.read_index.load(std::memory_order_relaxed);
    if (index == w.write_index.load(std::memory_order_acquire)) return false;
    sample = w.queue[index % w.capacity];
    w.read_index.store(index + 1, std::memory_order_release);
    return true;
}

ca_scan_counters ca_thermal_worker_counters(const ca_thermal_worker &w)
{
    return {w.accepted.load(), w.busy.load(), w.rate.load(), w.completed.load(),
            w.bad.load(), w.dropped.load()};
}
