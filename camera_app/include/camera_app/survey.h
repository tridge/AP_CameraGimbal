#pragma once
#include "camera_app/config.h"
#include "camera_app/metadata.h"
#include <stdint.h>
#include <time.h>

struct ca_survey_pose {
    int32_t lat, lon;
    float alt, ground, vn, ve;
};

// Reconstruct and smooth a straight waypoint leg from L1 telemetry. The caller
// must verify this is a waypoint leg: loiter cross-track error is radial.
struct ca_survey_path {
    ca_survey_pose anchor{};
    double course=0;
    unsigned last_distance=0;
    uint64_t updated_ms=0, stable_ms=0;
    bool update(const ca_survey_pose &, float bearing_deg, unsigned distance_m,
                float xtrack_m, uint64_t now);
    bool project(const ca_survey_pose &, uint64_t now, ca_survey_pose &) const;
};

inline unsigned ca_survey_positions(unsigned pattern)
{
    switch (pattern) {
    case CA_SURVEY_BOTH: return 9;
    case CA_SURVEY_LEFT_RIGHT:
    case CA_SURVEY_FORE_AFT: return 2;
    case CA_SURVEY_FORE_ONLY:
    case CA_SURVEY_FORE_WIDE:
    case CA_SURVEY_PORT:
    case CA_SURVEY_STARBOARD:
    case CA_SURVEY_AFT_ONLY: return 3;
    default: return 0;
    }
}

// SURV_LENS sets the grid; SURV_PHOTO, if set, takes the stills.
inline unsigned ca_survey_photo_lens(const ca_survey_config &c)
{
    return c.photo ? c.photo : c.lens;
}

inline float ca_survey_aspect(unsigned lens)
{
    return lens == 0 ? 1.25f : 16.0f / 9;
}

inline bool ca_survey_valid_hfov(float hfov)
{
    return hfov > 0 && hfov < 150;
}

// A fixed ground grid for one straight flight leg. No target moves during a burst.
struct ca_survey_grid {
    ca_survey_pose origin;
    double course, spacing, cross_spacing, speed, height, cycle_s;
    double side; // sideways offset of left/right columns in metres
    double budget[9];
    double first_yaw, first_pitch, first_slew, rate; // first view from the course (rad), its budgeted slew (s), deg/s
    unsigned slots[9], slot_count; // view IDs: original grid 0..8, forward pitch views 9..11, rear 12..14
    int fore_rows, aft_rows;
    uint64_t start_ms;
    float nominal_overlap;
    bool init(const ca_survey_pose &, const ca_survey_config &, float hfov,
              float aspect, float rate_deg_s, uint64_t now);
    void target(int64_t cycle, unsigned slot, int32_t &lat, int32_t &lon,
                int64_t &row, int &column) const;
    void target_ahead(const ca_survey_pose &, double lead_m, double fore_m, double aft_m,
                      unsigned slot, int32_t &lat, int32_t &lon, int64_t &row, int &column) const;
    // along-track distance of an ahead-aimed view from the aircraft at capture, negative behind
    double ahead_offset(unsigned slot, double fore_m, double aft_m) const;
    double along(const ca_survey_pose &) const;
    double cross_track(const ca_survey_pose &) const;
    double alignment_error(const ca_survey_pose &) const;
    double alignment_limit(const ca_survey_pose &) const;
    uint64_t deadline(uint64_t cycle_start, unsigned slot) const;
    // extra seconds to reach the first view from this earth-frame gimbal attitude
    double start_delay(double yaw, double pitch) const;
};

struct ca_survey_request {
    uint64_t session, generation, eligible_ms, deadline_ms;
    uint32_t leg;
    int32_t index;
    int64_t cycle, row;
    int column;
    unsigned slot, burst, lens;
    unsigned pattern, position, positions; // slot retains its original geometric meaning
    int32_t target_lat, target_lon;
    float target_alt, ground, nominal_hfov, hfov, aspect;
    float pointing_error_deg, residual_rate_deg_s;
    bool settled;
    bool target_terrain_uploaded;
};

struct ca_survey_result {
    ca_survey_request request;
    ca_metadata pose;
    ca_metadata optical; // pose with the lens calibration, read once for every output
    timespec captured_at;
    uint64_t frame_ms;
    int error;
    bool stream_queued;
    char path[512];
};

// NED direction (not normalised) of the image point at tangent offsets right/down of the boresight.
bool ca_survey_ray(const ca_metadata &m, double tx, double ty, double ned[3]);
// Clockwise footprint corners; attitude uses the firmware's level roll/pitch,
// vehicle-relative yaw convention. Returns false for sky/unbounded rays.
bool ca_survey_footprint(const ca_metadata &, float ground, float hfov, float aspect,
                         double points[4][2]);
// Sidecar and thermal-stream metadata share this exact record.
// Sets optical from pose; call once the pose is known.
void ca_survey_calibrate(ca_survey_result &);
bool ca_survey_json(const ca_survey_result &, char *, unsigned);
bool ca_survey_write_metadata(const ca_survey_result &);
