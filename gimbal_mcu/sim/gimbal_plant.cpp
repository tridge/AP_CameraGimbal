#include "gimbal_plant.h"

#include <algorithm>
#include <cmath>

namespace Sim {

namespace {

constexpr double G = 9.80665;
constexpr double DEG = M_PI / 180.0;
constexpr int R = Gimbal::ROLL, P = Gimbal::PITCH, Y = Gimbal::YAW;

Mat rx(double a) { return {{{1, 0, 0}, {0, std::cos(a), -std::sin(a)}, {0, std::sin(a), std::cos(a)}}}; }
Mat ry(double a) { return {{{std::cos(a), 0, std::sin(a)}, {0, 1, 0}, {-std::sin(a), 0, std::cos(a)}}}; }
Mat rz(double a) { return {{{std::cos(a), -std::sin(a), 0}, {std::sin(a), std::cos(a), 0}, {0, 0, 1}}}; }

Mat mul(const Mat &a, const Mat &b)
{
    Mat c{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            for (int k = 0; k < 3; k++) c[i][j] += a[i][k] * b[k][j];
    return c;
}
Vec apply(const Mat &a, const Vec &v)
{
    Vec c{};
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++) c[i] += a[i][k] * v[k];
    return c;
}
Vec back(const Mat &a, const Vec &v)  // transpose times v
{
    Vec c{};
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++) c[i] += a[k][i] * v[k];
    return c;
}
Vec cross(const Vec &a, const Vec &b)
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
Vec add(const Vec &a, const Vec &b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
Vec scale(const Vec &a, double s) { return {a[0] * s, a[1] * s, a[2] * s}; }

Mat base_rotation(const Vec &angle) { return mul(rz(angle[Y]), mul(ry(angle[R]), rx(angle[P]))); }

Vec rotation_vector(const Mat &from, const Mat &to)  // small rotation in the from frame
{
    Mat d{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            for (int k = 0; k < 3; k++) d[i][j] += from[k][i] * to[k][j];
    return {(d[2][1] - d[1][2]) / 2, (d[0][2] - d[2][0]) / 2, (d[1][0] - d[0][1]) / 2};
}

}  // namespace

Gimbal_Plant::Gimbal_Plant(const Plant_Config &config) : config_(config), random_(config.seed)
{
    set_base({});
}

void Gimbal_Plant::set_base(const Base_Motion &start)
{
    base_ = base_rotation(start.angle_rad);
    accel_ = start.accel_mss;
    base_w_ = base_dw_ = {};
}

// Recursive Newton-Euler: torque each joint must supply for the given acceleration.
Vec Gimbal_Plant::dynamics(const Vec &acc, const Vec &base_w, const Vec &base_dw) const
{
    const Mat to_yaw = rz(joint_[Y]), to_roll = ry(joint_[R]), to_camera = rx(joint_[P]);
    const Vec z{0, 0, 1}, y{0, 1, 0}, x{1, 0, 0};
    const auto link = [](const Mat &r, const Vec &axis, double speed, double accel, const Vec &w, const Vec &dw) {
        const Vec own = add(back(r, w), scale(axis, speed));
        const Vec rate = add(add(back(r, dw), scale(axis, accel)), cross(own, scale(axis, speed)));
        return std::pair<Vec, Vec>{own, rate};
    };
    const auto [wy, dwy] = link(to_yaw, z, speed_[Y], acc[Y], base_w, base_dw);
    const auto [wr, dwr] = link(to_roll, y, speed_[R], acc[R], wy, dwy);
    const auto [wc, dwc] = link(to_camera, x, speed_[P], acc[P], wr, dwr);
    const auto moment = [](const Vec &inertia, const Vec &w, const Vec &dw) {
        const Vec h{inertia[0] * w[0], inertia[1] * w[1], inertia[2] * w[2]};
        return add({inertia[0] * dw[0], inertia[1] * dw[1], inertia[2] * dw[2]}, cross(w, h));
    };
    // Weight and base acceleration act at the camera's centre of gravity.
    const Vec pull = back(camera_to_base(), back(base_, {-accel_[0], -accel_[1], -accel_[2] - G}));
    const Vec weight = cross(config_.camera_moment_kgm, pull);
    const Vec camera = add(moment(config_.camera_inertia, wc, dwc), scale(weight, -1));
    const Vec roll = add(moment(config_.roll_frame_inertia, wr, dwr), apply(to_camera, camera));
    const Vec yaw = add(moment(config_.yaw_frame_inertia, wy, dwy), apply(to_roll, roll));
    return {roll[1], camera[0], yaw[2]};
}

Mat Gimbal_Plant::camera_to_base() const { return mul(rz(joint_[Y]), mul(ry(joint_[R]), rx(joint_[P]))); }

void Gimbal_Plant::step(const float q_v[3], const Base_Motion &base)
{
    demands_[tick_ % 16] = {q_v[0], q_v[1], q_v[2]};
    const auto &demand = demands_[(tick_ + 16 - std::min(config_.demand_delay_ticks, tick_)) % 16];
    tick_++;
    const double tick_s = 1.0 / config_.tick_hz, dt = tick_s / config_.substeps;
    const Mat next = base_rotation(base.angle_rad);
    const Vec w = scale(rotation_vector(base_, next), 1.0 / tick_s);
    base_dw_ = scale(add(w, scale(base_w_, -1)), 1.0 / tick_s);
    accel_ = base.accel_mss;

    for (unsigned n = 0; n < config_.substeps; n++) {
        const Vec rest = dynamics({0, 0, 0}, w, base_dw_);
        Mat mass{};
        for (int j = 0; j < 3; j++) {
            Vec unit{};
            unit[j] = 1;
            const Vec column = dynamics(unit, w, base_dw_);
            for (int i = 0; i < 3; i++) mass[i][j] = column[i] - rest[i];
        }
        Vec drive;
        for (int i = 0; i < 3; i++) {
            // Positive voltage lowers the count. The roll joint angle is minus its count.
            const double toward = (i == R ? 1.0 : -1.0) * config_.motor_sign[i];
            torque_v_[i] += (toward * demand[i] - torque_v_[i]) * std::min(1.0, dt / config_.winding_s);
            drive[i] = config_.torque_nm_per_v[i] * torque_v_[i] - rest[i] + outside_[i] -
                       (config_.back_emf_nms[i] + config_.viscous_nms[i]) * speed_[i];
        }
        // Dry friction opposes motion and can hold a stopped joint. Two sweeps over the
        // coupled axes are enough at this step length.
        Vec friction{}, acc{};
        const auto solve = [&mass](const Vec &t) {
            const Mat &m = mass;
            const double a = m[1][1] * m[2][2] - m[1][2] * m[2][1], b = m[1][2] * m[2][0] - m[1][0] * m[2][2],
                         c = m[1][0] * m[2][1] - m[1][1] * m[2][0];
            const double det = m[0][0] * a + m[0][1] * b + m[0][2] * c;
            return Vec{(t[0] * a + t[1] * (m[0][2] * m[2][1] - m[0][1] * m[2][2]) +
                        t[2] * (m[0][1] * m[1][2] - m[0][2] * m[1][1])) / det,
                       (t[0] * b + t[1] * (m[0][0] * m[2][2] - m[0][2] * m[2][0]) +
                        t[2] * (m[0][2] * m[1][0] - m[0][0] * m[1][2])) / det,
                       (t[0] * c + t[1] * (m[0][1] * m[2][0] - m[0][0] * m[2][1]) +
                        t[2] * (m[0][0] * m[1][1] - m[0][1] * m[1][0])) / det};
        };
        acc = solve(drive);
        for (int sweep = 0; sweep < 2; sweep++) {
            for (int i = 0; i < 3; i++) {
                const double needed = friction[i] - mass[i][i] * (speed_[i] / dt + acc[i]);
                friction[i] = std::clamp(needed, -config_.coulomb_nm[i], config_.coulomb_nm[i]);
                acc = solve(add(drive, friction));
            }
        }
        for (int i = 0; i < 3; i++) {
            speed_[i] += acc[i] * dt;
            joint_[i] += speed_[i] * dt;
            if (joint_[i] < config_.stop_rad[i][0] || joint_[i] > config_.stop_rad[i][1]) {
                joint_[i] = std::clamp(joint_[i], config_.stop_rad[i][0], config_.stop_rad[i][1]);
                speed_[i] = 0;
            }
        }
    }
    base_ = next;
    base_w_ = w;
}

Gimbal::Imu_Raw Gimbal_Plant::imu()
{
    const Mat to_base = camera_to_base();
    const double cr = std::cos(joint_[R]), sr = std::sin(joint_[R]), cp = std::cos(joint_[P]), sp = std::sin(joint_[P]);
    const Vec own{speed_[P] - sr * speed_[Y], cp * speed_[R] + sp * cr * speed_[Y],
                  cp * cr * speed_[Y] - sp * speed_[R]};
    const Vec rate = add(own, back(to_base, base_w_));
    const Vec force = back(to_base, back(base_, {accel_[0], accel_[1], accel_[2] + G}));
    Vec a, g;
    for (int i = 0; i < 3; i++) {
        a[i] = (force[i] / G + config_.accel_noise_g * normal_(random_)) * 4096.0;
        g[i] = (rate[i] / DEG + config_.gyro_bias_degs[i] + config_.gyro_noise_degs * normal_(random_)) * 65.536;
    }
    const auto word = [](double v) { return static_cast<int16_t>(std::lround(std::clamp(v, -32768.0, 32767.0))); };
    // Camera axes to sensor axes, the inverse of the map in Imu_Filter.
    samples_[tick_ % 16] = {{word(a[0]), word(a[2]), word(-a[1])}, {word(g[0]), word(g[2]), word(-g[1])}, 3974};
    return samples_[(tick_ + 16 - std::min(config_.imu_delay_ticks, tick_)) % 16];
}

Gimbal::Encoder_Raw Gimbal_Plant::encoder() const
{
    Gimbal::Encoder_Raw raw{};
    for (int i = 0; i < 3; i++) {
        const long counts = NEUTRAL[i] + std::lround((i == R ? -1 : 1) * joint_[i] * 4096 / (2 * M_PI));
        raw.count[i] = static_cast<uint16_t>(((counts % 4096) + 4096) % 4096);
    }
    raw.valid_axes = Gimbal::ALL_AXES;
    return raw;
}

Gimbal::Stabiliser_Config Gimbal_Plant::controller_config(unsigned tick_hz)
{
    Gimbal::Stabiliser_Config c{};
    c.tick_hz = tick_hz;
    for (int i = 0; i < 3; i++) c.neutral_count[i] = static_cast<uint16_t>(NEUTRAL[i]);
    c.imu.accel_scale = {1, 1, 1};
    c.imu.gyro_alignment = Gimbal::gyro_alignment(0, 0);
    return c;
}

Gimbal::Euler Gimbal_Plant::camera() const
{
    const Mat r = mul(base_, camera_to_base());
    return {static_cast<float>(std::asin(-r[2][0])), static_cast<float>(std::atan2(r[2][1], r[2][2])),
            static_cast<float>(std::atan2(r[1][0], r[0][0]))};
}

Gimbal::Attitude Gimbal_Plant::vehicle(uint64_t time_us, bool inverted) const
{
    const Mat body = inverted ? mul(base_, ry(-M_PI)) : base_;
    // East-north-up from right-forward-up to north-east-down from forward-right-down.
    const int swap[3] = {1, 0, 2};
    const double sign[3] = {1, 1, -1};
    double n[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) n[i][j] = sign[i] * sign[j] * body[swap[i]][swap[j]];
    Gimbal::Attitude a{};
    const double w = std::sqrt(std::max(1e-9, 1 + n[0][0] + n[1][1] + n[2][2])) / 2;
    a.time_us = time_us;
    a.valid = true;
    a.quaternion_wxyz[0] = static_cast<float>(w);
    a.quaternion_wxyz[1] = static_cast<float>((n[2][1] - n[1][2]) / (4 * w));
    a.quaternion_wxyz[2] = static_cast<float>((n[0][2] - n[2][0]) / (4 * w));
    a.quaternion_wxyz[3] = static_cast<float>((n[1][0] - n[0][1]) / (4 * w));
    return a;
}

}  // namespace Sim
