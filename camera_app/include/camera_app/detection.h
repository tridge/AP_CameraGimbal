#pragma once

#include <stdint.h>

#include <deque>
#include <vector>

#include "camera_app/metadata.h"
#include "camera_app/terrain.h"

// DATA96 carrying a detection report; the payload follows CAMERA_DETECTION.
constexpr uint8_t CA_DETECTION_DATA96_TYPE = 68;
constexpr uint8_t CA_DETECTION_DATA96_LEN = 80;
constexpr uint16_t CA_DETECTION_TYPE_HEAT_SOURCE = 1;
constexpr uint16_t CA_DETECTION_FIRST_REPORT = 1, CA_DETECTION_LOST = 2;
// objects remembered, seen now or earlier; about 1 MiB when full
constexpr unsigned CA_DETECTION_OBJECTS = 8192;

enum ca_project_status { CA_PROJECT_OK, CA_PROJECT_NO_POSE, CA_PROJECT_NO_GEOMETRY, CA_PROJECT_HORIZON,
    CA_PROJECT_RANGE, CA_PROJECT_TERRAIN_PENDING, CA_PROJECT_NO_TERRAIN, CA_PROJECT_NO_CONVERGE };

typedef ca_terrain_state (*ca_terrain_lookup)(int32_t lat, int32_t lon, float &height);

struct ca_project_ground {
    ca_terrain_lookup lookup; // null: plane only
    bool have_plane;          // validated autopilot terrain height
    float plane;
};

// x,y are raw frame pixel coordinates; rotated_180 when the display is the raw frame rotated.
ca_project_status ca_project_pixel(const ca_metadata &pose, float hfov_deg, unsigned width, unsigned height,
    float x, float y, bool rotated_180, const ca_project_ground &ground,
    int32_t &lat_e7, int32_t &lon_e7, float &alt_m);

struct ca_detection {
    uint64_t image_ms; // monotonic
    uint64_t utc_us;   // 0 unknown
    int32_t lat_e7, lon_e7;
    float alt_m, peak_c, gap_c;
    uint32_t hot_count;
    float x, y;
};

struct ca_detection_report {
    uint32_t id;
    uint16_t flags;
    ca_detection last; // position is the object's mean
};

struct ca_tracker_config {
    unsigned confirm_ms = 0, lost_ms = 3000, radius_m = 20;
};

// Objects are remembered after they are lost, so one seen again at the same place keeps its ID.
class ca_detection_tracker {
public:
    void configure(const ca_tracker_config &c);
    // Detections must arrive in image time order; expires objects up to that time first.
    void add(const ca_detection &d);
    // Expire objects; call regularly whether or not frames arrive.
    void tick(uint64_t now_ms);
    // Next report due, in priority order: lost, first, update.
    bool next(uint64_t now_ms, ca_detection_report &report);
    // Lose every object in view, reporting those already reported. They are still remembered.
    void clear();
    // objects in view, and all remembered
    unsigned active() const { return unsigned(live.size()); }
    unsigned known() const { return unsigned(objects.size()-spare.size()); }
    uint32_t dropped() const { return lost_dropped; }

private:
    struct object {
        // lost: reported lost and out of view, kept for its ID; again: seen since it was lost
        bool used, confirmed, reported, lost, again;
        uint32_t id, count;
        uint64_t report_ms, reported_image_ms;
        double lat, lon, alt;
        ca_detection last;
    };
    void lose(object &o);
    void retire(uint32_t slot);
    uint32_t place();
    ca_detection_report report_for(const object &o, uint16_t flags) const;

    ca_tracker_config config;
    std::vector<object> objects;
    // slots in view (only these need the timers), and slots free for reuse
    std::vector<uint32_t> live, spare;
    std::deque<ca_detection_report> lost;
    uint32_t next_id = 1, lost_dropped = 0;
};

// Writes the 80 byte payload; boot_ms is the image time on the sender's boot clock.
void ca_detection_encode(const ca_detection_report &report, uint32_t boot_ms, uint8_t payload[96]);
