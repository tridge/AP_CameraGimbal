#pragma once

#include "camera_app/thermal_detect.h"

struct ca_thermal_worker;

struct ca_scan_config {
    ca_thermal_detect_config detector;
    unsigned rate_hz = 5;
    bool enabled = false;
};

struct ca_scan_sample {
    ca_thermal_detect_result scan;
    uint64_t mono_us, utc_us, generation, scan_us;
};

struct ca_scan_counters {
    uint32_t accepted, busy_drops, rate_drops, completed, bad_frames, result_drops;
};

// Configure, poll and close have one owner. Stop all producers before close.
ca_thermal_worker *ca_thermal_worker_open();
void ca_thermal_worker_close(ca_thermal_worker *worker);
bool ca_thermal_worker_configure(ca_thermal_worker &worker, const ca_scan_config &config);
bool ca_thermal_worker_submit(ca_thermal_worker &worker, const uint16_t *pixels,
    unsigned width, unsigned height, uint64_t mono_us, uint64_t utc_us);
bool ca_thermal_worker_poll(ca_thermal_worker &worker, ca_scan_sample &sample);
ca_scan_counters ca_thermal_worker_counters(const ca_thermal_worker &worker);
