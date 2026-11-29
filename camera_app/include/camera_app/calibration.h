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

void ca_calibration_reload(const ca_config &config);
float ca_correct_hfov(float nominal, unsigned focal_e4, float digital_zoom = 1);
// nominal_hfov is the frame's uncalibrated HFOV at its actual optical and digital zoom.
ca_optics ca_optics_sample(ca_cal_lens lens, float nominal_hfov, uint64_t frame_ms);
