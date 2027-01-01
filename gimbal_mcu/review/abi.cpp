// The stabiliser and the independent plant for stock_*.py
#include <cstring>
#include "own_plant.h"
#include "../core/stabiliser.h"
#include "../drivers/commutation.h"
using namespace Gimbal;
struct S { Own::Plant p; Stabiliser s{}; float table[70][3]{}; };
extern "C" {
S *s_new(const uint16_t neutral[3], const float *k, const float *table, int entries, int inverted, unsigned seed, const double *gain, const double *joint) {
    S *s = new S; s->p.inverted = inverted; s->p.random.seed(seed); for (int i = 0; i < 3; i++) s->p.gain[i] = gain[i], s->p.joint[i] = joint[i];
    for (int i = 0; i < entries * 3; i++) s->table[i / 3][i % 3] = table[i];
    Stabiliser_Config c{}; c.tick_hz = 4000; c.heading_settle_ms = 0;
    for (int i = 0; i < 3; i++) { c.neutral_count[i] = neutral[i]; }
    c.imu.accel_offset = {k[0], k[1], k[2]}; c.imu.accel_scale = {k[3], k[4], k[5]}; c.imu.gyro_alignment = gyro_alignment(k[6], k[7]); c.imu.gyro_offset = {k[8], k[9], k[10]};
    c.imu.gyro_offset_table = s->table; c.imu.gyro_offset_entries = uint8_t(entries);
    if (!s->s.init(c)) { delete s; return nullptr; } return s;
}
// phys: accel g then gyro deg/s in firmware axes (right, forward, up)
void s_plant(S *s, const float q[3], const double v[6], const double push[3], double phys[6], double joint[3], float quat[4], double truth[3]) {
    for (int i = 0; i < 3; i++) s->p.outside[i] = push[i];
    s->p.step(q, {{v[0], v[1], v[2]}, {v[3], v[4], v[5]}}); int16_t a[3], g[3]; s->p.imu(a, g);
    phys[0] = a[0] / 4096., phys[1] = -a[2] / 4096., phys[2] = a[1] / 4096.; phys[3] = g[0] / 65.536, phys[4] = -g[2] / 65.536, phys[5] = g[1] / 65.536;
    for (int i = 0; i < 3; i++) joint[i] = s->p.joint[i]; s->p.quaternion(quat); truth[0] = s->p.roll(), truth[1] = s->p.elevation(), truth[2] = s->p.heading();
}
void s_command(S *s, float pitch, float yaw) { s->s.command_angle(pitch, yaw); }
void s_step(S *s, uint64_t us, const int16_t raw[7], const uint16_t count[3], int enable, int mode, const float rate[2], const float *quat, uint64_t quat_us, double out[40], int st[6]) {
    Stabiliser_Input in{}; in.time_us = us; for (int i = 0; i < 3; i++) in.imu.accel[i] = raw[i], in.imu.gyro[i] = raw[3 + i], in.encoder.count[i] = count[i], in.voltage_limit_v[i] = 5;
    in.imu.temperature = raw[6]; in.imu_valid = true; in.encoder.valid_axes = 7; in.enable = enable; in.yaw_mode = mode ? Yaw_Mode::FOLLOW : Yaw_Mode::LOCK; in.rate_rads[1] = rate[0]; in.rate_rads[2] = rate[1];
    if (quat_us) { in.aircraft.valid = true; in.aircraft.time_us = quat_us; for (int i = 0; i < 4; i++) in.aircraft.quaternion_wxyz[i] = quat[i]; }
    Stabiliser_Output o; s->s.step(in, o); const auto &e = s->s.estimator(); double *p = out;
    *p++ = e.attitude().roll_rad, *p++ = e.attitude().pitch_rad, *p++ = e.attitude().yaw_rad; for (float q : o.q_v) *p++ = q;
    *p++ = o.target_rad[1], *p++ = o.target_rad[2], *p++ = e.noise(), *p++ = e.rejecting();
    for (int i = 0; i < 3; i++) for (auto *l : {&s->s.angle_loop(i), &s->s.rate_loop(i)}) *p++ = l->error(), *p++ = l->integral(), *p++ = l->output();
    *p++ = e.bias_rads().x, *p++ = e.bias_rads().y, *p++ = e.bias_rads().z;
    st[0] = int(o.state), st[1] = int(o.mount), st[2] = int(o.faults), st[3] = int(o.attitude_status), st[4] = o.aided, st[5] = o.limited_axes;
}
void s_commutate(uint16_t count, float v, uint16_t ccr[3]) { const Phase_Compares c = commutate(count, v); memcpy(ccr, &c, 6); }
}
