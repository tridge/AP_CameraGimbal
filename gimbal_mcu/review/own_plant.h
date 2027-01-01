// Independent review plant. Shares no code with sim/. Everything is in aerospace frames:
// world NED, body forward-right-down. Joints: yaw about down (right +), roll about forward
// (right +), pitch about right (up +). Rigid bodies by Newton-Euler in the world frame.
// Conversions to the A8's raw words come from stock code (stock_signs.py):
//   chip x = camera right, chip y = camera up, chip z = camera backwards
//   pitch count rises pitching up, roll count falls rolling right, yaw count falls yawing right
//   positive q voltage pushes every count down
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <random>
namespace Own {
using V = std::array<double, 3>;
using M = std::array<V, 3>;
inline V operator+(V a, V b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
inline V operator-(V a, V b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
inline V operator*(double k, V a) { return {k * a[0], k * a[1], k * a[2]}; }
inline double dot(V a, V b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline V cross(V a, V b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
inline M mul(const M &a, const M &b) { M r{}; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) for (int k = 0; k < 3; k++) r[i][j] += a[i][k] * b[k][j]; return r; }
inline V app(const M &a, V v) { return {dot(a[0], v), dot(a[1], v), dot(a[2], v)}; }
inline V tapp(const M &a, V v) { return {a[0][0] * v[0] + a[1][0] * v[1] + a[2][0] * v[2], a[0][1] * v[0] + a[1][1] * v[1] + a[2][1] * v[2], a[0][2] * v[0] + a[1][2] * v[1] + a[2][2] * v[2]}; }
inline V col(const M &a, int j) { return {a[0][j], a[1][j], a[2][j]}; }
inline M turn(int axis, double t) { // right-hand rotation about one axis
    const double c = std::cos(t), s = std::sin(t); M r{}; const int j = (axis + 1) % 3, k = (axis + 2) % 3;
    r[axis][axis] = 1; r[j][j] = r[k][k] = c; r[j][k] = -s; r[k][j] = s; return r;
}
inline M rpy(double roll, double pitch, double yaw) { return mul(turn(2, yaw), mul(turn(1, pitch), turn(0, roll))); }

struct Vehicle { V rpy{}; V accel_g{}; }; // attitude, and acceleration in NED

struct Plant {
    V gain{80, 150, 80};      // roll, pitch, yaw: rad/s^2 per volt
    V inertia{1.2e-4, 1e-4, 1.5e-4};
    double damping = 1.0, coulomb = 2.0, winding = 1e-4; // 1/s, rad/s^2, s
    V joint{}, rate{}, current{}; // roll, pitch, yaw
    V flip{1, 1, 1};              // a reversed motor is -1
    bool inverted = false; double hz = 4000;
    V outside{};                  // rad/s^2
    V gyro_bias{};                // rad/s in chip axes
    double accel_noise = 20, gyro_noise = 8; // counts
    std::mt19937 random{1};
    M base_{}, cam_{}; V w_base{}, al_base{}, w_cam{}; Vehicle now{}; bool started = false;
    M mount(const Vehicle &v) const { return inverted ? mul(rpy(v.rpy[0], v.rpy[1], v.rpy[2]), turn(0, M_PI)) : rpy(v.rpy[0], v.rpy[1], v.rpy[2]); }
    M camera_of(const M &b) const { return mul(b, mul(turn(2, joint[2]), mul(turn(0, joint[0]), turn(1, joint[1])))); }
    // one controller tick. q_v in roll, pitch, yaw
    void step(const float q_v[3], const Vehicle &v) {
        const double dt = 1 / hz; const M next = mount(v);
        if (!started) { base_ = next; started = true; }
        M d{}; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) for (int k = 0; k < 3; k++) d[i][j] += next[i][k] * base_[j][k];
        const V w = (0.5 / dt) * V{d[2][1] - d[1][2], d[0][2] - d[2][0], d[1][0] - d[0][1]};
        al_base = (1 / dt) * (w - w_base); w_base = w; base_ = next; now = v;
        const int sub = 4; const double h = dt / sub;
        for (int n = 0; n < sub; n++) {
            for (int i = 0; i < 3; i++) current[i] += (q_v[i] - current[i]) * h / (winding + h);
            const M y = mul(base_, turn(2, joint[2])), r = mul(y, turn(0, joint[0])), c = mul(r, turn(1, joint[1]));
            const V axis[3] = {col(base_, 2), col(y, 0), col(r, 1)}; const M *frame[3] = {&y, &r, &c}; // yaw, roll, pitch
            const int id[3] = {2, 0, 1};
            const double I[3][3] = {{0, 0, .3 * inertia[2]}, {0.3 * inertia[0], 0, .2 * inertia[2]}, {.7 * inertia[0], inertia[1], .5 * inertia[2]}};
            auto torque = [&](const double acc[3]) {
                V wi = w_base, ai = al_base, t[3]; 
                for (int b = 0; b < 3; b++) {
                    const double qd = rate[id[b]];
                    ai = ai + acc[b] * axis[b] + qd * cross(wi, axis[b]); wi = wi + qd * axis[b];
                    const V wl = tapp(*frame[b], wi), al = tapp(*frame[b], ai);
                    const V L{I[b][0] * wl[0], I[b][1] * wl[1], I[b][2] * wl[2]}, A{I[b][0] * al[0], I[b][1] * al[1], I[b][2] * al[2]};
                    t[b] = app(*frame[b], A + cross(wl, L));
                }
                t[1] = t[1] + t[2]; t[0] = t[0] + t[1];
                return V{dot(axis[0], t[0]), dot(axis[1], t[1]), dot(axis[2], t[2])};
            };
            const double zero[3]{}; const V h0 = torque(zero); M mass{};
            for (int j = 0; j < 3; j++) { double e[3]{}; e[j] = 1; const V m = torque(e) - h0; for (int i = 0; i < 3; i++) mass[i][j] = m[i]; }
            V rhs; static const double push[3] = {1, -1, 1}; // roll right, pitch down, yaw right for +V
            for (int b = 0; b < 3; b++) { const int a = id[b];
                rhs[b] = inertia[a] * (push[a] * flip[a] * gain[a] * current[a] - damping * rate[a] - coulomb * std::tanh(rate[a] / 0.01) + outside[a]) - h0[b]; }
            const double det = dot(col(mass, 0), cross(col(mass, 1), col(mass, 2)));
            const V acc{dot(rhs, cross(col(mass, 1), col(mass, 2))) / det, dot(col(mass, 0), cross(rhs, col(mass, 2))) / det, dot(col(mass, 0), cross(col(mass, 1), rhs)) / det};
            for (int b = 0; b < 3; b++) { rate[id[b]] += acc[b] * h; joint[id[b]] += rate[id[b]] * h; }
        }
        cam_ = camera_of(base_); const M y = mul(base_, turn(2, joint[2])), r = mul(y, turn(0, joint[0]));
        w_cam = w_base + rate[2] * col(base_, 2) + rate[0] * col(y, 0) + rate[1] * col(r, 1);
    }
    static int16_t word(double v) { return static_cast<int16_t>(std::lround(std::fmax(-32768, std::fmin(32767, v)))); }
    void imu(int16_t accel[3], int16_t gyro[3]) {
        std::normal_distribution<double> n;
        const V f = tapp(cam_, now.accel_g - V{0, 0, 1}), w = tapp(cam_, w_cam); // fwd, right, down
        const V fc{f[1], -f[2], -f[0]}, wc{w[1], -w[2], -w[0]};                  // chip x right, y up, z back
        for (int i = 0; i < 3; i++) { accel[i] = word(fc[i] * 4096 + accel_noise * n(random)); gyro[i] = word((wc[i] + gyro_bias[i]) * 180 / M_PI * 65.536 + gyro_noise * n(random)); }
    }
    uint16_t count(int axis, int neutral) const { static const int s[3] = {-1, 1, -1}; return static_cast<uint16_t>(((std::lround(neutral + s[axis] * joint[axis] * 4096 / (2 * M_PI)) % 4096) + 4096) % 4096); }
    void quaternion(float q[4]) const { const double cr = std::cos(now.rpy[0] / 2), sr = std::sin(now.rpy[0] / 2), cp = std::cos(now.rpy[1] / 2), sp = std::sin(now.rpy[1] / 2), cy = std::cos(now.rpy[2] / 2), sy = std::sin(now.rpy[2] / 2);
        q[0] = float(cr * cp * cy + sr * sp * sy); q[1] = float(sr * cp * cy - cr * sp * sy); q[2] = float(cr * sp * cy + sr * cp * sy); q[3] = float(cr * cp * sy - sr * sp * cy); }
    // where the lens really looks, and the roll of an upright picture (an inverted gimbal's own up is the vehicle's down)
    double elevation() const { return std::asin(std::fmax(-1, std::fmin(1, -cam_[2][0]))); }
    double heading() const { return std::atan2(cam_[1][0], cam_[0][0]); }
    double roll() const { const double s = inverted ? -1 : 1; return std::atan2(s * cam_[2][1], s * cam_[2][2]); }
};
}  // namespace Own
