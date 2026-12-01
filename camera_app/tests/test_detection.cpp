#include "camera_app/detection.h"
#include "camera_app/survey.h"
#include "camera_app/targeting.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static ca_terrain_state terrain_mode = CA_TERRAIN_MISSING;
static float terrain_base = 0, terrain_slope = 0; // height rises with latitude
static int32_t terrain_lat0 = 0;

static bool terrain_ridge = false; // an 80 m wall from 40 to 60 m north

static ca_terrain_state terrain(int32_t lat, int32_t, float &height)
{
    const float north = float((lat-terrain_lat0)*1e-7*111319.5);
    height = terrain_base + terrain_slope*north;
    if (terrain_ridge && north >= 40 && north <= 60) height += 80;
    return terrain_mode;
}

static ca_metadata pose(float pitch_deg, float yaw_deg, float gimbal_yaw_deg = 0)
{
    ca_metadata m{};
    m.have_position = m.have_vehicle_attitude = m.have_gimbal_attitude = true;
    m.lat_e7 = -353000000; m.lon_e7 = 1491000000; m.alt_amsl_m = 700;
    m.vehicle_yaw_rad = yaw_deg*M_PI/180;
    m.gimbal_pitch_rad = pitch_deg*M_PI/180;
    m.gimbal_yaw_rad = gimbal_yaw_deg*M_PI/180;
    return m;
}

static void offset(const ca_metadata &m, int32_t lat, int32_t lon, double &north, double &east)
{
    north = (lat-m.lat_e7)*1e-7*111319.5;
    east = (lon-m.lon_e7)*1e-7*111319.5*cos(m.lat_e7*1e-7*M_PI/180);
}

static void test_projection()
{
    const ca_project_ground plane{nullptr, true, 600};
    int32_t lat, lon; float alt; double n, e;
    // Straight down: the centre pixel is under the aircraft.
    auto m = pose(-90, 0);
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(n) < 0.05 && fabs(e) < 0.05 && alt == 600);
    // Looking down with the image top to the north: right of centre is east, below centre is south.
    const double edge = 100*tan(12.1*M_PI/180);
    assert(ca_project_pixel(m, 24.2f, 640, 512, 639.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(e-edge) < 0.1 && fabs(n) < 0.1);
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 511.5f, false, plane, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(n+edge*512/640) < 0.1 && fabs(e) < 0.1);
    // A rotated frame mirrors both axes.
    assert(ca_project_pixel(m, 24.2f, 640, 512, 639.5f, 511.5f, true, plane, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(e+edge) < 0.1 && fabs(n-edge*512/640) < 0.1);
    // 45 degrees down, heading east plus gimbal yaw north-east: range equals height.
    m = pose(-45, 90, -45);
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(n-100*M_SQRT1_2) < 0.2 && fabs(e-100*M_SQRT1_2) < 0.2);
    // Vehicle roll and pitch do not tilt the ray again.
    m.vehicle_roll_rad = 0.6f; m.vehicle_pitch_rad = 0.3f;
    int32_t lat2, lon2;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat2, lon2, alt) == CA_PROJECT_OK);
    assert(lat2 == lat && lon2 == lon);
    // Gimbal roll turns the image about the boresight.
    m = pose(-90, 0); m.gimbal_roll_rad = M_PI/2;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 639.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(n+edge) < 0.1 && fabs(e) < 0.1);

    // Limits.
    assert(ca_project_pixel(pose(-4, 0), 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_HORIZON);
    m = pose(-6, 0); m.alt_amsl_m = 1200;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_RANGE);
    m = pose(-45, 0); m.have_gimbal_attitude = false;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_NO_POSE);
    assert(ca_project_pixel(pose(-45, 0), 0, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_NO_GEOMETRY);
    m = pose(-45, 0); m.alt_amsl_m = 590;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, plane, lat, lon, alt) == CA_PROJECT_NO_CONVERGE);

    // Terrain: missing without a plane, pending, a slope that converges, one that does not.
    m = pose(-45, 0);
    terrain_lat0 = m.lat_e7;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, false, 0}, lat, lon, alt) == CA_PROJECT_NO_TERRAIN);
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, true, 600}, lat, lon, alt) == CA_PROJECT_OK);
    terrain_mode = CA_TERRAIN_PENDING;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, true, 600}, lat, lon, alt) == CA_PROJECT_TERRAIN_PENDING);
    terrain_mode = CA_TERRAIN_READY; terrain_base = 600; terrain_slope = 0.2f;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, false, 0}, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    // ground rises 0.2 m per metre north: intersection near 100/1.2 = 83 m
    assert(n > 80 && n < 87 && fabs(alt-(600+0.2*n)) < 2.5);
    // near the horizon a small height step is a large ground step: iterate until the position settles
    m = pose(-8, 0);
    terrain_slope = 0.02f;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, false, 0}, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    {
        // exact intersection of the ray with the slope
        const double t = tan(8*M_PI/180), exact = 100/(t+0.02);
        assert(fabs(n-exact) < 2.5 && fabs(alt-(600+0.02*n)) < 0.1);
    }
    m = pose(-45, 0);
    // ground rising faster than the ray falls is met well short of the flat-ground point
    terrain_slope = 1.5f;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, false, 0}, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(n-40) < 0.5 && fabs(alt-(600+1.5*n)) < 1);
    // a ridge in the way is where the ray ends, not the ground beyond it at the starting height
    terrain_slope = 0; terrain_ridge = true;
    assert(ca_project_pixel(m, 24.2f, 640, 512, 319.5f, 255.5f, false, {terrain, false, 0}, lat, lon, alt) == CA_PROJECT_OK);
    offset(m, lat, lon, n, e);
    assert(fabs(n-40) < 0.5 && alt == 680);
    terrain_ridge = false;
    terrain_mode = CA_TERRAIN_MISSING;
}

static ca_detection at(uint64_t ms, double north = 0, double east = 0, float peak = 80)
{
    ca_detection d{};
    d.image_ms = ms; d.utc_us = 0;
    d.lat_e7 = -353000000 + int32_t(lrint(north/111319.5*1e7));
    d.lon_e7 = 1491000000 + int32_t(lrint(east/(111319.5*cos(35.3*M_PI/180))*1e7));
    d.alt_m = 600; d.peak_c = peak; d.gap_c = 12; d.hot_count = 5; d.x = 10; d.y = 20;
    return d;
}

static void test_tracker()
{
    ca_detection_report r;
    {   // first report at once, then at most one a second, then lost by timer alone
        ca_detection_tracker t;
        assert(!t.next(1000, r));
        t.add(at(1000));
        assert(t.next(1000, r) && r.id == 1 && r.flags == CA_DETECTION_FIRST_REPORT && r.last.image_ms == 1000);
        assert(!t.next(1000, r));
        for (uint64_t ms = 1200; ms < 2000; ms += 200) {
            t.add(at(ms, 0, 0, 90));
            assert(!t.next(ms, r));
        }
        assert(t.next(2000, r) && r.id == 1 && r.flags == 0 && r.last.image_ms == 1800 && r.last.peak_c == 90);
        // no new detection: no update however long we wait
        assert(!t.next(3500, r));
        t.tick(4799);
        assert(!t.next(4799, r) && t.active() == 1);
        t.tick(4800);
        assert(t.next(4800, r) && r.id == 1 && r.flags == CA_DETECTION_LOST && r.last.image_ms == 1800);
        assert(!t.next(4800, r) && t.active() == 0);
        // seen again at the same place, however much later: the same ID, with no first flag
        t.add(at(1800000, 3, 0, 70));
        assert(t.next(1800000, r) && r.id == 1 && r.flags == 0 && r.last.peak_c == 70 && t.active() == 1);
        // LOST is exempt from the spacing
        t.clear();
        assert(t.next(1800001, r) && r.id == 1 && r.flags == CA_DETECTION_LOST && t.known() == 1);
        // somewhere else is another object
        t.add(at(1900000, 100, 0));
        assert(t.next(1900000, r) && r.id == 2 && r.flags == CA_DETECTION_FIRST_REPORT && t.known() == 2);
    }
    {   // a sighting after the lost time follows the lost report even when the main loop was stalled
        ca_detection_tracker t;
        t.add(at(1000));
        assert(t.next(1000, r) && r.id == 1);
        t.add(at(9000)); // processed before any tick
        assert(t.next(9000, r) && r.id == 1 && r.flags == CA_DETECTION_LOST && r.last.image_ms == 1000);
        assert(t.next(9000, r) && r.id == 1 && r.flags == 0 && r.last.image_ms == 9000);
        // a confirmed object that could not be reported in time is dropped, not announced late
        ca_detection_tracker late;
        late.add(at(1000));
        late.tick(10000);
        assert(!late.next(10000, r) && late.active() == 0 && late.known() == 0);
    }
    {   // with confirmation on, an object seen again needs two sightings before it is back
        ca_detection_tracker t;
        ca_tracker_config c; c.confirm_ms = 500;
        t.configure(c);
        t.add(at(1000));
        t.add(at(1200));
        assert(t.next(1200, r) && r.id == 1 && r.flags == CA_DETECTION_FIRST_REPORT);
        t.tick(5000);
        assert(t.next(5000, r) && r.flags == CA_DETECTION_LOST);
        t.add(at(60000));
        assert(!t.next(60000, r) && t.active() == 0);
        t.add(at(60200));
        assert(t.next(60200, r) && r.id == 1 && r.flags == 0 && t.active() == 1);
        // the sighting before it was lost does not count towards that, however long the window
        ca_detection_tracker w;
        c.confirm_ms = 5000; c.lost_ms = 1000;
        w.configure(c);
        w.add(at(1000));
        w.add(at(1200));
        assert(w.next(1200, r) && r.flags == CA_DETECTION_FIRST_REPORT);
        w.add(at(3200));
        assert(w.next(3200, r) && r.flags == CA_DETECTION_LOST && !w.next(3200, r) && w.active() == 0);
        w.add(at(3400));
        assert(w.next(3400, r) && r.id == 1 && r.flags == 0);
        // nor does an object lost before confirmation was turned on come back at one sighting
        ca_detection_tracker late;
        late.add(at(1000));
        assert(late.next(1000, r));
        late.tick(5000);
        assert(late.next(5000, r) && r.flags == CA_DETECTION_LOST);
        c.confirm_ms = 500; c.lost_ms = 3000;
        late.configure(c);
        late.add(at(9000));
        assert(!late.next(9000, r));
        late.add(at(9300));
        assert(late.next(9300, r) && r.id == 1 && r.flags == 0);
    }
    {   // the mean of positions either side of the antimeridian stays there
        ca_detection_tracker t;
        ca_detection a = at(1000), b = at(1100);
        a.lat_e7 = b.lat_e7 = 0;
        a.lon_e7 = 1799999990; b.lon_e7 = -1799999990;
        t.add(a); t.add(b);
        assert(t.active() == 1 && t.next(1100, r));
        assert(abs(abs(r.last.lon_e7)-1800000000) <= 1);
    }
    {   // with confirmation turned off, a lost object is back at its next sighting
        ca_detection_tracker t;
        ca_tracker_config c; c.confirm_ms = 500; c.lost_ms = 1000;
        t.configure(c);
        t.add(at(1000));
        t.add(at(1200));
        assert(t.next(1200, r) && r.flags == CA_DETECTION_FIRST_REPORT);
        t.tick(3000);
        assert(t.next(3000, r) && r.flags == CA_DETECTION_LOST);
        t.add(at(5000));
        assert(!t.next(5000, r) && t.active() == 0);
        c.confirm_ms = 0;
        t.configure(c);
        // the sighting already made does not count: the next one does
        assert(t.active() == 0 && !t.next(5000, r));
        t.add(at(5200));
        assert(t.active() == 1 && t.next(5200, r) && r.id == 1 && r.flags == 0);
    }
    {   // a sighting before detection was turned off does not confirm one after
        ca_detection_tracker t;
        ca_tracker_config c; c.confirm_ms = 500; c.lost_ms = 1000;
        t.configure(c);
        t.add(at(1000));
        t.add(at(1200));
        assert(t.next(1200, r));
        t.tick(3000);
        assert(t.next(3000, r) && r.flags == CA_DETECTION_LOST);
        t.add(at(5000));
        t.clear();
        t.add(at(5200));
        assert(!t.next(5200, r));
        t.add(at(5400));
        assert(t.next(5400, r) && r.id == 1 && r.flags == 0);
    }
    {   // enabling confirmation while a first report is pending
        ca_detection_tracker t;
        t.add(at(1000));
        ca_tracker_config c; c.confirm_ms = 500;
        t.configure(c);
        assert(!t.next(1000, r));
        t.add(at(1200));
        t.configure(c);
        assert(t.next(1200, r) && r.flags == CA_DETECTION_FIRST_REPORT);
    }
    {   // turning confirmation off releases what was waiting for it
        ca_detection_tracker t;
        ca_tracker_config c; c.confirm_ms = 500;
        t.configure(c);
        t.add(at(1000));
        assert(!t.next(1000, r));
        c.confirm_ms = 0;
        t.configure(c);
        assert(t.next(1100, r) && r.flags == CA_DETECTION_FIRST_REPORT);
    }
    {   // association by distance; the reported position is the mean
        ca_detection_tracker t;
        t.add(at(1000, 0, 0));
        t.add(at(1100, 10, 0));
        t.add(at(1200, 100, 0));
        assert(t.active() == 2);
        assert(t.next(1200, r) && r.id == 1);
        assert(abs(r.last.lat_e7-at(0, 5, 0).lat_e7) <= 1 && r.last.image_ms == 1100);
        assert(t.next(1200, r) && r.id == 2 && !t.next(1200, r));
        // out of order or repeated image times are ignored
        t.add(at(1100, 0, 0, 200));
        assert(!t.next(5000, r));
    }
    {   // sightings too far apart to confirm are not part of the position reported later
        ca_detection_tracker t;
        ca_tracker_config c; c.confirm_ms = 300;
        t.configure(c);
        t.add(at(1000, 11));
        t.add(at(1500));
        t.add(at(1700));
        ca_detection_report r;
        assert(t.next(1700, r) && r.flags == CA_DETECTION_FIRST_REPORT && r.last.lat_e7 == at(0).lat_e7);
    }
    {   // confirmation
        ca_detection_tracker t;
        ca_tracker_config c; c.confirm_ms = 2000;
        t.configure(c);
        t.add(at(1000));
        assert(!t.next(1000, r));
        t.add(at(3500)); // too late to confirm: the first expired, this starts another
        assert(!t.next(3500, r) && t.active() == 1);
        t.add(at(4000));
        assert(t.next(4000, r) && r.id == 2 && r.flags == CA_DETECTION_FIRST_REPORT);
        // a second sighting exactly at the confirm time still confirms
        ca_detection_tracker edge;
        ca_tracker_config e; e.confirm_ms = 1000;
        edge.configure(e);
        edge.add(at(1000));
        edge.add(at(2000));
        assert(edge.next(2000, r) && r.id == 1 && r.flags == CA_DETECTION_FIRST_REPORT);
        // an unconfirmed object expires silently
        t.add(at(4000, 200, 0));
        assert(t.active() == 2);
        t.tick(6001);
        assert(t.active() == 1 && !t.next(6001, r));
    }
    {   // every place taken by an object in view: the one unseen longest goes, with LOST
        ca_detection_tracker t;
        for (unsigned i = 0; i < CA_DETECTION_OBJECTS; i++) t.add(at(1000+i/8, 100.0*(i%128), 100.0*(i/128)));
        unsigned sent = 0;
        while (t.next(2100, r)) sent++;
        assert(sent == CA_DETECTION_OBJECTS);
        t.add(at(3000, -5000, 0));
        assert(t.active() == CA_DETECTION_OBJECTS && t.known() == CA_DETECTION_OBJECTS);
        assert(t.next(3000, r) && r.id == 1 && r.flags == CA_DETECTION_LOST);
        assert(t.next(3000, r) && r.id == CA_DETECTION_OBJECTS+1 && r.flags == CA_DETECTION_FIRST_REPORT);
        // clear loses everything that was reported, and remembers it
        t.clear();
        sent = 0;
        while (t.next(3000, r)) { assert(r.flags == CA_DETECTION_LOST); sent++; }
        assert(sent == CA_DETECTION_OBJECTS && t.active() == 0 && t.dropped() == 0);
        assert(t.known() == CA_DETECTION_OBJECTS);
        // a new object now takes the place of the one out of view longest, with no report for it
        t.add(at(9000, -6000, 0));
        assert(t.next(9000, r) && r.id == CA_DETECTION_OBJECTS+2 && r.flags == CA_DETECTION_FIRST_REPORT);
        assert(!t.next(9000, r) && t.known() == CA_DETECTION_OBJECTS);
        // and one of the many remembered is still found by where it is
        t.add(at(9100, 100.0*5, 100.0*40, 66));
        assert(t.next(9100, r) && r.flags == 0 && r.last.peak_c == 66 && r.id == 40*128+5+1);
    }
}

static void test_packet(const char *golden_path)
{
    ca_detection_report r{};
    r.id = 0x01020304; r.flags = CA_DETECTION_FIRST_REPORT;
    r.last.utc_us = UINT64_C(1795000000123456);
    r.last.lat_e7 = -353632610; r.last.lon_e7 = 1491652370; r.last.alt_m = 584.5f;
    r.last.peak_c = 213.25f; r.last.gap_c = 12.75f;
    uint8_t p[96];
    memset(p, 0xff, sizeof(p));
    ca_detection_encode(r, 0x00a1b2c3, p);
    char hex[2*CA_DETECTION_DATA96_LEN+1];
    for (unsigned i = 0; i < CA_DETECTION_DATA96_LEN; i++) snprintf(hex+2*i, 3, "%02x", p[i]);
    for (unsigned i = CA_DETECTION_DATA96_LEN; i < 96; i++) assert(p[i] == 0);
    char golden[256] = "";
    FILE *f = fopen(golden_path, "r");
    assert(f && fgets(golden, sizeof(golden), f));
    fclose(f);
    golden[strcspn(golden, "\r\n")] = 0;
    if (strcmp(golden, hex)) {
        printf("packet %s\ngolden %s\n", hex, golden);
        assert(false);
    }
}

int main(int argc, char **argv)
{
    test_projection();
    test_tracker();
    test_packet(argc > 1 ? argv[1] : "tests/detection_golden.hex");
    puts("detection tests passed");
    return 0;
}
