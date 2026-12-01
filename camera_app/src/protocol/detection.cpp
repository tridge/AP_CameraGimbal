#include "camera_app/detection.h"

#include <math.h>
#include <string.h>

#include "camera_app/survey.h"
#include "camera_app/targeting.h"

namespace {
constexpr double rad = M_PI/180;
constexpr double min_down = 0.0871557; // sin(5 deg)
constexpr double max_range_m = 5000;

double metres(double lat0, double lon0, double lat1, double lon1)
{
    double north = (lat1-lat0)*1e-7*111319.5;
    double east = remainder((lon1-lon0)*1e-7, 360.0)*111319.5*cos(lat0*1e-7*rad);
    return hypot(north, east);
}

// MISSING falls back to the plane.
ca_project_status ground_at(const ca_project_ground &g, int32_t lat, int32_t lon, float &height)
{
    ca_terrain_state state = g.lookup ? g.lookup(lat, lon, height) : CA_TERRAIN_MISSING;
    if (state == CA_TERRAIN_READY && isfinite(height)) return CA_PROJECT_OK;
    if (state == CA_TERRAIN_PENDING) return CA_PROJECT_TERRAIN_PENDING;
    if (!g.have_plane || !isfinite(g.plane)) return CA_PROJECT_NO_TERRAIN;
    height = g.plane;
    return CA_PROJECT_OK;
}

void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p+2, v >> 16); }
void put64(uint8_t *p, uint64_t v) { put32(p, v); put32(p+4, v >> 32); }
void putf(uint8_t *p, float v) { uint32_t u; memcpy(&u, &v, 4); put32(p, u); }
}

ca_project_status ca_project_pixel(const ca_metadata &m, float hfov, unsigned width, unsigned height,
    float x, float y, bool rotated, const ca_project_ground &ground,
    int32_t &lat_e7, int32_t &lon_e7, float &alt_m)
{
    if (!m.have_position || !m.have_vehicle_attitude || !m.have_gimbal_attitude) return CA_PROJECT_NO_POSE;
    if (!isfinite(hfov) || hfov <= 0 || hfov >= 180 || !width || !height || !isfinite(x) || !isfinite(y))
        return CA_PROJECT_NO_GEOMETRY;
    // Pixel centres; square pixels.
    double h = tan(hfov*rad/2);
    double tx = ((x+0.5)/width*2-1)*h, ty = ((y+0.5)/height*2-1)*h*height/width;
    if (rotated) { tx = -tx; ty = -ty; }
    double ray[3];
    if (!ca_survey_ray(m, tx, ty, ray)) return CA_PROJECT_NO_POSE;
    double length = sqrt(ray[0]*ray[0]+ray[1]*ray[1]+ray[2]*ray[2]);
    if (ray[2]/length < min_down) return CA_PROJECT_HORIZON;

    const double unit[3] = {ray[0]/length, ray[1]/length, ray[2]/length};
    // Height of the ray above the ground at slant distance t, and where that is.
    struct sample { int32_t lat, lon; float ground; double above; };
    const auto along = [&](double t, sample &s) {
        s.lat = m.lat_e7; s.lon = m.lon_e7;
        float alt = m.alt_amsl_m;
        if (!ca_targeting_predict_position(&s.lat, &s.lon, &alt, unit[0]*t, unit[1]*t, 0, 1))
            return CA_PROJECT_NO_GEOMETRY;
        const ca_project_status status = ground_at(ground, s.lat, s.lon, s.ground);
        if (status == CA_PROJECT_OK) s.above = m.alt_amsl_m-unit[2]*t-s.ground;
        return status;
    };
    sample far;
    ca_project_status status = along(0, far);
    if (status != CA_PROJECT_OK) return status;
    if (far.above <= 0) return CA_PROJECT_NO_CONVERGE;
    // Walk out along the ray to the first ground it meets, so a ridge in the way is not seen through.
    // Ground features narrower than a step can be missed.
    double t0 = 0, t1 = 0;
    for (;;) {
        t1 = t0+(t0 < 500 ? 10 : 25);
        if (t1 > max_range_m) return CA_PROJECT_RANGE;
        status = along(t1, far);
        if (status != CA_PROJECT_OK) return status;
        if (far.above <= 0) break;
        t0 = t1;
    }
    for (unsigned pass = 0; pass < 9; pass++) {
        const double mid = (t0+t1)/2;
        sample s;
        status = along(mid, s);
        if (status != CA_PROJECT_OK) return status;
        if (s.above <= 0) { t1 = mid; far = s; }
        else t0 = mid;
    }
    lat_e7 = far.lat; lon_e7 = far.lon; alt_m = far.ground;
    return CA_PROJECT_OK;
}

void ca_detection_tracker::configure(const ca_tracker_config &c)
{
    const bool enabling_confirmation = !config.confirm_ms && c.confirm_ms;
    config = c;
    // with confirmation off nothing may stay tentative: a lost object is back at its next sighting
    for (auto &o : objects) {
        if (!o.used) continue;
        if (!c.confirm_ms) o.confirmed = true;
        else if (enabling_confirmation && (!o.reported || o.lost)) o.confirmed = o.again = false;
    }
}

// A reported object goes out of view: one LOST report, and it is kept for its ID.
void ca_detection_tracker::lose(object &o)
{
    if (lost.size() == CA_DETECTION_OBJECTS) {
        lost.pop_front();
        lost_dropped++;
    }
    lost.push_back(report_for(o, CA_DETECTION_LOST));
    o.lost = true;
    // seeing it again must be confirmed again, by two sightings after this
    o.confirmed = config.confirm_ms == 0;
    o.again = false;
}

void ca_detection_tracker::retire(uint32_t slot)
{
    objects[slot].used = false;
    spare.push_back(slot);
}

ca_detection_report ca_detection_tracker::report_for(const object &o, uint16_t flags) const
{
    ca_detection_report r{o.id, flags, o.last};
    r.last.lat_e7 = int32_t(lrint(o.lat));
    r.last.lon_e7 = int32_t(lrint(o.lon));
    r.last.alt_m = float(o.alt);
    return r;
}

// A slot for a new object. When all are taken the object unseen longest goes: one out of view
// if there is one, else one never confirmed, else any, with LOST if it was reported.
uint32_t ca_detection_tracker::place()
{
    if (!spare.empty()) {
        const uint32_t slot = spare.back();
        spare.pop_back();
        return slot;
    }
    if (objects.size() < CA_DETECTION_OBJECTS) {
        objects.emplace_back();
        return uint32_t(objects.size()-1);
    }
    const auto rank = [](const object &o) { return o.lost ? 0 : o.confirmed ? 2 : 1; };
    uint32_t slot = 0;
    for (uint32_t i = 1; i < objects.size(); i++) {
        const auto &o = objects[i], &b = objects[slot];
        if (rank(o) < rank(b) || (rank(o) == rank(b) && o.last.image_ms < b.last.image_ms)) slot = i;
    }
    auto &o = objects[slot];
    if (!o.lost) {
        if (o.reported) lose(o);
        for (auto &l : live) if (l == slot) { l = live.back(); live.pop_back(); break; }
    }
    return slot;
}

void ca_detection_tracker::add(const ca_detection &d)
{
    // what is out of view by this image's time is lost first, however late it is processed
    tick(d.image_ms);
    object *best = nullptr;
    double best_distance = 0;
    // a degree of latitude is 111 km: skip most objects without the trigonometry
    const double band = config.radius_m*100.0;
    for (auto &o : objects) {
        if (!o.used || fabs(d.lat_e7-o.lat) > band) continue;
        double distance = metres(o.lat, o.lon, d.lat_e7, d.lon_e7);
        if (distance > config.radius_m) continue;
        // ties go to the lower ID
        if (!best || distance < best_distance || (distance == best_distance && o.id < best->id)) {
            best = &o;
            best_distance = distance;
        }
    }
    if (best) {
        auto &o = *best;
        if (d.image_ms <= o.last.image_ms) return;
        const bool timely = (!o.lost || o.again) && d.image_ms-o.last.image_ms <= config.confirm_ms;
        // too late to confirm a new object: the wait starts again from this sighting alone
        if (!o.confirmed && !o.reported && !timely) o.count = 0;
        // a bounded mean: steady for a fixed source, yet able to follow one that drifts
        if (o.count < 50) o.count++;
        o.lat += (d.lat_e7-o.lat)/o.count;
        // shortest way round, so a mean across the antimeridian stays there
        o.lon = remainder(o.lon+remainder(d.lon_e7-o.lon, 3600000000.0)/o.count, 3600000000.0);
        o.alt += (d.alt_m-o.alt)/o.count;
        if (!o.confirmed && timely) o.confirmed = true;
        o.last = d;
        o.again = o.lost;
        if (o.lost && o.confirmed) {
            // back in view under the ID it had
            o.lost = o.again = false;
            live.push_back(uint32_t(best-objects.data()));
        }
        return;
    }
    const uint32_t slot = place();
    auto &o = objects[slot];
    o = object{};
    o.used = true;
    o.confirmed = config.confirm_ms == 0;
    o.id = next_id++;
    o.count = 1;
    o.lat = d.lat_e7;
    o.lon = d.lon_e7;
    o.alt = d.alt_m;
    o.last = d;
    live.push_back(slot);
}

void ca_detection_tracker::tick(uint64_t now_ms)
{
    const uint64_t tentative_ms = config.confirm_ms > 1000 ? config.confirm_ms : 1000;
    for (size_t i = 0; i < live.size();) {
        auto &o = objects[live[i]];
        const uint64_t age = now_ms < o.last.image_ms ? 0 : now_ms-o.last.image_ms;
        // A tentative object lasts through its deadline, so a sighting exactly then still confirms it.
        if (o.reported || o.confirmed ? age < config.lost_ms : age <= tentative_ms) {
            i++;
            continue;
        }
        // an object never reported goes silently, whether or not it was confirmed
        if (o.reported) lose(o);
        else retire(live[i]);
        live[i] = live.back();
        live.pop_back();
    }
}

bool ca_detection_tracker::next(uint64_t now_ms, ca_detection_report &report)
{
    if (!lost.empty()) {
        report = lost.front();
        lost.pop_front();
        return true;
    }
    object *due = nullptr;
    for (auto slot : live) {
        auto &o = objects[slot];
        if (!o.confirmed) continue;
        if (!o.reported) {
            if (!due || due->reported || o.id < due->id) due = &o;
        } else if (o.last.image_ms > o.reported_image_ms && now_ms-o.report_ms >= 1000 &&
                   (!due || (due->reported && o.report_ms < due->report_ms))) {
            due = &o;
        }
    }
    if (!due) return false;
    report = report_for(*due, due->reported ? 0 : CA_DETECTION_FIRST_REPORT);
    due->reported = true;
    due->report_ms = now_ms;
    due->reported_image_ms = due->last.image_ms;
    return true;
}

void ca_detection_tracker::clear()
{
    for (auto slot : live) {
        if (objects[slot].reported) lose(objects[slot]);
        else retire(slot);
    }
    live.clear();
    // a sighting from before this confirms nothing after it
    for (auto &o : objects) o.again = false;
}

void ca_detection_encode(const ca_detection_report &r, uint32_t boot_ms, uint8_t p[96])
{
    memset(p, 0, 96);
    p[0] = 1;                        // version
    p[1] = 0;                        // camera_device_id
    put16(p+2, CA_DETECTION_TYPE_HEAT_SOURCE);
    put16(p+4, r.flags);
    p[6] = 255;                      // level unknown
    put64(p+8, r.last.utc_us);
    put32(p+16, boot_ms);
    put32(p+20, r.id);
    put32(p+24, uint32_t(r.last.lat_e7));
    put32(p+28, uint32_t(r.last.lon_e7));
    putf(p+32, r.last.alt_m);
    for (unsigned i = 36; i < 80; i += 4) put32(p+i, 0x7fc00000); // NaN: h_acc, radius, vel_n, vel_e, heading, data
    putf(p+56, r.last.peak_c);
    putf(p+60, r.last.gap_c);
}
