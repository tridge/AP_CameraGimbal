#pragma once
#include <stdint.h>
#include <time.h>
#include "camera_app/config.h"
#include "camera_app/survey.h"
#include <atomic>

// Experimental discovery value; not an upstream MAVLink enum allocation.
#define CA_VIDEO_STREAM_TYPE_HTTP_MATROSKA 200U
#define CA_RAW_THERMAL_STREAM_ID 3U
struct ca_thermal_stream;
int ca_thermal_stream_open(ca_thermal_stream **result, unsigned rtsp_port, bool simulated,
                           const ca_config *settings);
int ca_thermal_stream_configure(ca_thermal_stream *, const ca_config *settings);
// The video backend owns the session and supplies its existing recording path.
int ca_thermal_stream_recording(ca_thermal_stream *, bool active, const char *video_path);
// The raw recording's file while one is open (copied under its lock); false, and "", if none is.
bool ca_thermal_stream_record_path(ca_thermal_stream *, char *path, size_t size);
void ca_thermal_stream_publish(ca_thermal_stream *, const uint16_t *pixels,
                               const timespec *captured_at, uint8_t gain, bool rotated_180);
// Sensor counts read as Kelvin x 64 by assumption (native ZT30), labelled
// "assumed_sensor_kelvin_64" rather than the MT11's "sensor_kelvin_64".
void ca_thermal_stream_publish_assumed(ca_thermal_stream *, const uint16_t *pixels,
                                       const timespec *captured_at, uint8_t gain, bool rotated_180, uint64_t received_us=0);
void ca_thermal_stream_source_timeout(ca_thermal_stream *, unsigned milliseconds);
void ca_thermal_stream_publish_terrain(ca_thermal_stream *, const uint16_t *pixels,
                                      uint64_t capture_us, const char *telemetry, uint8_t gain, float hfov,
                                      const ca_metadata *pose=nullptr, const timespec *utc=nullptr, bool rotated_180 = false,
                                      bool recorded = false);
void ca_thermal_stream_close(ca_thermal_stream *);
unsigned ca_thermal_stream_port();
bool ca_thermal_stream_available();
unsigned ca_thermal_stream_fps();
bool ca_thermal_stream_enabled();
void ca_thermal_stream_enable(bool enabled);
int ca_thermal_stream_capture(ca_thermal_stream *, const char *root,
                              const ca_survey_request &, ca_survey_result &,
                              const std::atomic<uint64_t> &generation);
// A detection report as sent to the ground station. Reports of the last two seconds are
// repeated in every frame's metadata, so a reader that misses frames still gets them.
struct ca_thermal_detection {
    uint32_t id;
    uint16_t flags;
    int32_t lat_e7, lon_e7;
    float alt_m, peak_c, gap_c, x, y;
    uint64_t utc_us, image_ms; // image_ms on the clock of capture_monotonic_us
};
void ca_thermal_stream_detection(const ca_thermal_detection &);
// Deterministic full-depth fixture shared by SITL and codec validation.
void ca_thermal_test_pattern(uint16_t *pixels, uint64_t frame_id);
