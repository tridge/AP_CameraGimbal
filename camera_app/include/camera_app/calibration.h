#pragma once

#include "camera_app/config.h"
#include "camera_app/metadata.h"

struct ca_optics {
    ca_cal_lens lens;
    bool have_pose, have_earth_rotation, history_fallback;
    ca_metadata pose;
    double R[3][3]; // Camera FRD to NED when have_earth_rotation is true.
    float hfov_deg, nominal_hfov_deg;
    int16_t trim_cd[3];
    uint16_t focal_e4;
    uint32_t cal_id;
};

namespace ca_rotation
{
using Matrix = double[3][3];
void rotation(double roll, double pitch, double yaw, Matrix &r);
void relative(const Matrix &platform, const Matrix &camera, Matrix &out);
void euler(const Matrix &r, double &roll, double &pitch, double &yaw);
void quaternion(const Matrix &r, double wxyz[4]);
} // namespace ca_rotation

// The pose and HFOV a writer attaches to a frame. Without a sample: the current raw state, HFOV unknown.
inline void ca_optics_metadata(const ca_optics *optics, ca_metadata *metadata)
{
    if (optics) {
        *metadata = optics->pose;
        return;
    }
    ca_metadata_snapshot(metadata);
    metadata->hfov_deg = 0;
}
// A sample with nothing applied: the given pose and field of view.
inline ca_optics ca_optics_raw(ca_cal_lens lens, float hfov, const ca_metadata &pose)
{
    ca_optics o{};
    o.lens = lens;
    o.focal_e4 = 10000;
    o.hfov_deg = o.nominal_hfov_deg = hfov;
    o.pose = pose;
    o.pose.hfov_deg = hfov;
    return o;
}
// A sample with no lens: the current raw pose and the given field of view.
inline ca_optics ca_optics_uncalibrated(float hfov)
{
    ca_metadata pose;
    ca_metadata_snapshot(&pose);
    return ca_optics_raw(CA_CAL_NONE, hfov, pose);
}
inline bool ca_optics_applied(const ca_optics &o)
{
    return o.trim_cd[0] || o.trim_cd[1] || o.trim_cd[2] || o.focal_e4 != 10000;
}

// Survey lens numbering: 0 thermal, 1 wide, 2 zoom.
inline ca_cal_lens ca_survey_cal_lens(unsigned lens)
{
#if defined(APCAM_TARGET) && APCAM_TARGET == APCAM_TARGET_ZR10
    if (lens == 1) return CA_CAL_ZOOM;
#endif
    return lens == 0 ? CA_CAL_THERMAL : lens == 2 ? CA_CAL_ZOOM : CA_CAL_WIDE;
}

void ca_calibration_reload(const ca_config &config);
float ca_correct_hfov(float nominal, unsigned focal_e4, float digital_zoom = 1);
// nominal_hfov is the frame's uncalibrated HFOV at its actual optical and digital zoom.
ca_optics ca_optics_sample(ca_cal_lens lens, float nominal_hfov, uint64_t frame_ms);
// The same correction for a raw pose the caller already holds for the image.
ca_optics ca_optics_from_pose(ca_cal_lens lens, float nominal_hfov, const ca_metadata &raw);
// "optics":{...} JSON member saying which lens and what calibration the pose already includes.
size_t ca_optics_json(const ca_optics &optics, char *output, size_t capacity);
