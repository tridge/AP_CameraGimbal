#pragma once

#include "apcam/config.h"
#include "camera_app/thermal_worker.h"

// Process-wide scan worker shared by the frame producers and the MAVLink server.
// Started by the first configure that enables detection.
bool ca_detector_start();
// Stop every producer first.
void ca_detector_stop();
// False when detection is wanted and the worker cannot be started.
bool ca_detector_configure(const ca_detect_config &config);
bool ca_detector_enabled();
// mono_us is CLOCK_MONOTONIC receipt time. A null pose is looked up by time.
void ca_detector_submit(const uint16_t *pixels, unsigned width, unsigned height, uint64_t mono_us,
    uint64_t utc_us, bool rotated_180, float hfov_deg, const ca_metadata *pose = nullptr,
    const float *ground_m = nullptr, bool ground_fixed = false, bool recorded = false);
// A frame the producer held back as too late to place: counted as unusable.
void ca_detector_late();
bool ca_detector_poll(ca_scan_sample &sample);
ca_scan_counters ca_detector_counters();
