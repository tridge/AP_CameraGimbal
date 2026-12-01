#include "camera_app/thermal_detector.h"
#include "camera_app/calibration.h"

#include <atomic>

static std::atomic<ca_thermal_worker *> detector{nullptr};
static std::atomic<bool> detector_enabled{false};
static std::atomic<uint32_t> late_frames{0};

bool ca_detector_start()
{
    if (detector.load()) return true;
    auto *worker = ca_thermal_worker_open();
    detector.store(worker);
    return worker != nullptr;
}

void ca_detector_stop()
{
    detector_enabled.store(false);
    ca_thermal_worker_close(detector.exchange(nullptr));
    late_frames.store(0);
}

bool ca_detector_configure(const ca_detect_config &c)
{
    auto *worker = detector.load();
    if (!worker) {
        // The worker and its frame buffers exist only once detection has been enabled. A start
        // that fails is tried again the next time the settings are applied.
        if (!c.enable) return true;
        (void)ca_detector_start();
        worker = detector.load();
    }
    if (!worker) return false;
    ca_scan_config scan;
    scan.enabled = c.enable;
    scan.rate_hz = c.rate_hz;
    scan.detector.gap_bins = c.gap;
    static_assert(int(ca_detect_allowance::fixed) == CA_DETECT_FIXED &&
                  int(ca_detect_allowance::capped) == CA_DETECT_CAPPED &&
                  int(ca_detect_allowance::square_root) == CA_DETECT_ROOT &&
                  int(ca_detect_allowance::fixed_then_root) == CA_DETECT_FIXED_ROOT &&
                  int(ca_detect_allowance::proportional) == CA_DETECT_PROPORTIONAL, "allowance order");
    scan.detector.allowance = ca_detect_allowance(c.allow);
    scan.detector.log_otsu = c.log;
    if (!ca_thermal_worker_configure(*worker, scan)) return false;
    detector_enabled.store(c.enable);
    return true;
}

bool ca_detector_enabled()
{
    return detector_enabled.load(std::memory_order_relaxed);
}

void ca_detector_submit(const uint16_t *pixels, unsigned width, unsigned height, uint64_t mono_us,
    uint64_t utc_us, bool rotated_180, float hfov_deg, const ca_metadata *pose, const float *ground_m,
    bool ground_fixed, bool recorded)
{
    auto *worker = detector.load(std::memory_order_relaxed);
    if (!worker || !ca_detector_enabled() || !ca_thermal_worker_wants(*worker, mono_us)) return;
    ca_scan_context context{};
    context.rotated_180 = rotated_180;
    context.hfov_deg = hfov_deg;
    if (ground_m) {
        context.have_ground = true;
        context.ground_m = *ground_m;
        context.ground_fixed = ground_fixed;
    }
    if (pose) {
        context.pose = *pose;
        context.have_pose = true;
    } else {
        context.have_pose = ca_metadata_at(mono_us/1000, &context.pose);
    }
    if (context.have_pose && !recorded) {
        const auto optics = ca_optics_from_pose(CA_CAL_THERMAL, hfov_deg, context.pose);
        context.pose = optics.pose;
        context.hfov_deg = optics.hfov_deg;
    }
    (void)ca_thermal_worker_submit(*worker, pixels, width, height, mono_us, utc_us, &context);
}

void ca_detector_late()
{
    if (ca_detector_enabled()) late_frames.fetch_add(1, std::memory_order_relaxed);
}

bool ca_detector_poll(ca_scan_sample &sample)
{
    auto *worker = detector.load();
    return worker && ca_thermal_worker_poll(*worker, sample);
}

ca_scan_counters ca_detector_counters()
{
    auto *worker = detector.load();
    auto counters = worker ? ca_thermal_worker_counters(*worker) : ca_scan_counters{};
    counters.bad_frames += late_frames.load(std::memory_order_relaxed);
    return counters;
}
