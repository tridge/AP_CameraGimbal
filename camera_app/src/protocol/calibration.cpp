#include "camera_app/calibration.h"

#include <cmath>
#include <cstring>
#include <pthread.h>

namespace ca_rotation
{
void rotation(double roll, double pitch, double yaw, Matrix &r)
{
    const double cr = cos(roll), sr = sin(roll), cp = cos(pitch), sp = sin(pitch), cy = cos(yaw),
                 sy = sin(yaw);
    r[0][0] = cy * cp;
    r[0][1] = cy * sp * sr - sy * cr;
    r[0][2] = cy * sp * cr + sy * sr;
    r[1][0] = sy * cp;
    r[1][1] = sy * sp * sr + cy * cr;
    r[1][2] = sy * sp * cr - cy * sr;
    r[2][0] = -sp;
    r[2][1] = cp * sr;
    r[2][2] = cp * cr;
}

void relative(const Matrix &platform, const Matrix &camera, Matrix &out)
{
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < 3; j++) {
            out[i][j] = 0;
            for (unsigned k = 0; k < 3; k++)
                out[i][j] += platform[k][i] * camera[k][j];
        }
}

void euler(const Matrix &r, double &roll, double &pitch, double &yaw)
{
    const double horizontal = hypot(r[0][0], r[1][0]);
    pitch = atan2(-r[2][0], horizontal);
    roll = horizontal > 1e-8 ? atan2(r[2][1], r[2][2]) : 0;
    yaw = horizontal > 1e-8 ? atan2(r[1][0], r[0][0]) : atan2(-r[0][1], r[1][1]);
}

void quaternion(const Matrix &r, double q[4])
{
    const double trace = r[0][0] + r[1][1] + r[2][2];
    if (trace > 0) {
        q[0] = sqrt(1 + trace) / 2;
        for (int i = 0; i < 3; i++)
            q[i + 1] = (r[(i + 2) % 3][(i + 1) % 3] - r[(i + 1) % 3][(i + 2) % 3]) / (4 * q[0]);
    } else {
        int i = r[1][1] > r[0][0] ? 1 : 0;
        if (r[2][2] > r[i][i])
            i = 2;
        const int j = (i + 1) % 3, k = (i + 2) % 3;
        q[i + 1] = sqrt(1 + r[i][i] - r[j][j] - r[k][k]) / 2;
        q[0] = (r[k][j] - r[j][k]) / (4 * q[i + 1]);
        q[j + 1] = (r[i][j] + r[j][i]) / (4 * q[i + 1]);
        q[k + 1] = (r[i][k] + r[k][i]) / (4 * q[i + 1]);
    }
}
} // namespace ca_rotation

namespace
{
constexpr ca_lens_calibration identity{0, 0, 0, 10000, 0};
ca_lens_calibration lenses[CA_CAL_NONE] = {identity, identity, identity};
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

void reported_rotation(const ca_metadata &m, bool earth, ca_rotation::Matrix &r)
{
    ca_rotation::rotation(m.gimbal_roll_rad, m.gimbal_pitch_rad,
                          (earth ? double(m.vehicle_yaw_rad) : 0) + m.gimbal_yaw_rad, r);
}

void interpolate(const ca_metadata_interval &interval, bool earth, ca_rotation::Matrix &out)
{
    ca_rotation::Matrix a, b;
    reported_rotation(interval.before, earth, a);
    reported_rotation(interval.after, earth, b);
    double p[4], q[4], dot = 0;
    ca_rotation::quaternion(a, p);
    ca_rotation::quaternion(b, q);
    for (int i = 0; i < 4; i++)
        dot += p[i] * q[i];
    // Choose the shorter arc between the two equivalent quaternion signs.
    if (dot < 0) {
        for (double &v : q)
            v = -v;
        dot = -dot;
    }
    double right = interval.fraction, left = 1 - right;
    if (dot < 0.999999) {
        const double theta = acos(dot);
        left = sin(theta * left) / sin(theta);
        right = sin(theta * right) / sin(theta);
    }
    double norm = 0;
    for (int i = 0; i < 4; i++) {
        q[i] = left * p[i] + right * q[i];
        norm += q[i] * q[i];
    }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            double v = 2 * q[i + 1] * q[j + 1];
            if (i == j)
                v += 2 * q[0] * q[0] - norm;
            else
                v += ((i + 1) % 3 == j ? -2 : 2) * q[0] * q[4 - i - j];
            out[i][j] = v / norm;
        }
}
} // namespace

void ca_calibration_reload(const ca_config &config)
{
    pthread_mutex_lock(&lock);
    memcpy(lenses, config.calibration, sizeof(lenses));
    pthread_mutex_unlock(&lock);
}

float ca_correct_hfov(float nominal, unsigned focal_e4, float digital_zoom)
{
    if (!(nominal > 0 && nominal < 180 && focal_e4 && digital_zoom >= 1 &&
          std::isfinite(digital_zoom)))
        return 0;
    if (focal_e4 == 10000 && digital_zoom == 1)
        return nominal;
    return 360 / M_PI * atan(tan(nominal * M_PI / 360) / (focal_e4 * 0.0001 * digital_zoom));
}

// out.pose holds the raw pose on entry; interval, when given, is the history pair it came from.
static ca_optics correct(ca_optics out, ca_cal_lens lens, float nominal_hfov,
                         const ca_metadata_interval *history)
{
    out.lens = lens;
    if (lens < CA_CAL_WIDE || lens >= CA_CAL_NONE) {
        // A composed (side-by-side) image has no one view axis or field of view: clear both.
        out.lens = CA_CAL_NONE;
        out.focal_e4 = 10000;
        out.pose.have_gimbal_attitude = false;
        out.pose.hfov_deg = 0;
        return out;
    }
    pthread_mutex_lock(&lock);
    const auto cal = lenses[lens];
    pthread_mutex_unlock(&lock);
    out.nominal_hfov_deg = nominal_hfov;
    out.trim_cd[0] = cal.roll;
    out.trim_cd[1] = cal.tilt;
    out.trim_cd[2] = cal.pan;
    out.focal_e4 = cal.focal;
    out.cal_id = cal.id;
    out.hfov_deg = ca_correct_hfov(nominal_hfov, cal.focal);
    if (!(out.hfov_deg > 0)) out.focal_e4 = 10000; // no field of view to scale
    auto &m = out.pose;
    const bool mapped = history != nullptr;
    const ca_metadata_interval interval = history ? *history : ca_metadata_interval{};
    m.hfov_deg = out.hfov_deg;
    out.have_pose = m.have_gimbal_attitude && std::isfinite(m.gimbal_roll_rad) &&
                    std::isfinite(m.gimbal_pitch_rad) && std::isfinite(m.gimbal_yaw_rad);
    if (!out.have_pose) {
        // nothing to rotate: report the trim as not applied
        out.trim_cd[0] = out.trim_cd[1] = out.trim_cd[2] = 0;
        return out;
    }
    out.have_earth_rotation = m.have_vehicle_attitude && std::isfinite(m.vehicle_yaw_rad);
    const double heading = out.have_earth_rotation ? m.vehicle_yaw_rad : 0;
    ca_rotation::Matrix base;
    reported_rotation(m, out.have_earth_rotation, base);
    if (!(cal.roll || cal.tilt || cal.pan)) {
        if (out.have_earth_rotation)
            memcpy(out.R, base, sizeof(base));
        return out;
    }
    if (mapped && interval.fraction > 0)
        interpolate(interval, out.have_earth_rotation, base);
    const double unit = M_PI / 18000;
    const double v[] = {unit * cal.roll, unit * cal.tilt, unit * cal.pan};
    const double angle = hypot(hypot(v[0], v[1]), v[2]);
    const double a = sin(angle) / angle, b = 2 * pow(sin(angle / 2) / angle, 2);
    // Rodrigues exponential of the camera-frame rotation vector.
    const ca_rotation::Matrix cross = {{0, -v[2], v[1]}, {v[2], 0, -v[0]}, {-v[1], v[0], 0}};
    const double cosine = cos(angle);
    ca_rotation::Matrix corrected{};
    for (int j = 0; j < 3; j++)
        for (int k = 0; k < 3; k++) {
            const double delta = (k == j ? cosine : 0) + a * cross[k][j] + b * v[k] * v[j];
            for (int i = 0; i < 3; i++)
                corrected[i][j] += base[i][k] * delta;
        }
    if (out.have_earth_rotation)
        memcpy(out.R, corrected, sizeof(corrected));
    double roll, pitch, yaw;
    ca_rotation::euler(corrected, roll, pitch, yaw);
    m.gimbal_roll_rad = roll;
    m.gimbal_pitch_rad = pitch;
    m.gimbal_yaw_rad = remainder(yaw - heading, 2 * M_PI);
    // The raw Euler rates cannot be transformed without a roll rate.
    if (cal.tilt || cal.pan)
        m.gimbal_yaw_rate_rad_s = m.gimbal_pitch_rate_rad_s = NAN;
    return out;
}

ca_optics ca_optics_sample(ca_cal_lens lens, float nominal_hfov, uint64_t frame_ms)
{
    ca_optics out{};
    ca_metadata_interval interval{};
    const bool mapped = frame_ms && ca_metadata_at(frame_ms, &out.pose, &interval);
    if (!mapped)
        ca_metadata_snapshot(&out.pose);
    out.history_fallback = frame_ms && !mapped;
    return correct(out, lens, nominal_hfov, mapped ? &interval : nullptr);
}

ca_optics ca_optics_from_pose(ca_cal_lens lens, float nominal_hfov, const ca_metadata &raw)
{
    ca_optics out{};
    out.pose = raw;
    return correct(out, lens, nominal_hfov, nullptr);
}
