// C entry points so that compare_stock.py can drive the plant and the stabiliser.
#include <new>

#include "../sim/gimbal_plant.h"

using namespace Gimbal;

namespace {
struct Session {
    Sim::Gimbal_Plant plant;
    Stabiliser stabiliser{};
    float table[65][3]{};
    Sim::Base_Motion base{};
    bool inverted{};
};
}  // namespace

extern "C" {

Session *session_new(const uint16_t neutral[3], const float *calibration, const float *table, int entries, unsigned seed,
                     int inverted, const double base_rad[3])
{
    Sim::Plant_Config c;
    c.seed = seed;
    c.demand_delay_ticks = 0;
    c.imu_delay_ticks = 0;
    Session *s = new Session{Sim::Gimbal_Plant(c)};
    for (int i = 0; i < entries * 3; i++) s->table[i / 3][i % 3] = table[i];
    Stabiliser_Config config{};
    config.tick_hz = 4000;
    for (int i = 0; i < 3; i++) config.neutral_count[i] = neutral[i];
    const float *k = calibration;
    config.imu.accel_offset = {k[0], k[1], k[2]};
    config.imu.accel_scale = {k[3], k[4], k[5]};
    config.imu.gyro_alignment = gyro_alignment(k[6], k[7]);
    config.imu.gyro_offset = {k[8], k[9], k[10]};
    config.imu.gyro_offset_table = s->table;
    config.imu.gyro_offset_entries = static_cast<uint8_t>(entries);
    s->inverted = inverted;
    s->base.angle_rad = {base_rad[0], base_rad[1], base_rad[2]};
    s->plant.set_base(s->base);
    config.heading_settle_ms = 0;  // as stock, see deviation 9 in stabiliser.h
    if (!s->stabiliser.init(config)) {
        delete s;
        return nullptr;
    }
    return s;
}

void session_free(Session *s) { delete s; }

// Physical camera-axis acceleration (g) and rate (deg/s), joint angles in degrees.
void session_sense(Session *s, double acc[3], double gyro[3], double joint_deg[3], double vehicle_wxyz[4])
{
    const Imu_Raw raw = s->plant.imu();
    acc[0] = raw.accel[0] / 4096.0, acc[1] = -raw.accel[2] / 4096.0, acc[2] = raw.accel[1] / 4096.0;
    gyro[0] = raw.gyro[0] / 65.536, gyro[1] = -raw.gyro[2] / 65.536, gyro[2] = raw.gyro[1] / 65.536;
    for (int i = 0; i < 3; i++) joint_deg[i] = s->plant.joint_rad()[i] * 180 / M_PI;
    const Attitude a = s->plant.vehicle(0, s->inverted);
    for (int i = 0; i < 4; i++) vehicle_wxyz[i] = a.quaternion_wxyz[i];
}

void session_advance(Session *s, const float q_v[3], const double base_rad[3])
{
    for (int i = 0; i < 3; i++) s->base.angle_rad[i] = base_rad[i];
    s->plant.step(q_v, s->base);
}

void session_disturb(Session *s, const double torque_nm[3]) { s->plant.disturb({torque_nm[0], torque_nm[1], torque_nm[2]}); }

void session_joint(Session *s, const double rad[3]) { s->plant.set_joint({rad[0], rad[1], rad[2]}); }

void session_camera(Session *s, double deg[3])
{
    const Euler e = s->plant.camera();
    deg[0] = e.roll_rad * 180 / M_PI, deg[1] = e.pitch_rad * 180 / M_PI, deg[2] = e.yaw_rad * 180 / M_PI;
}

int session_command(Session *s, float pitch_rad, float yaw_rad) { return s->stabiliser.command_angle(pitch_rad, yaw_rad); }

// out: roll, pitch, yaw deg | q roll, pitch, yaw | targets pitch, yaw deg | bias x y z deg/s | R |
//      per axis roll, pitch, yaw: angle err int out, rate err int out | raw yaw deg
void session_step(Session *s, uint64_t time_us, const int16_t raw[7], const uint16_t count[3], int enable, int mode,
                  const float rate_rads[2], const float *vehicle_wxyz, uint64_t vehicle_us, double *out, int *state)
{
    Stabiliser_Input in{};
    in.time_us = time_us;
    for (int i = 0; i < 3; i++) {
        in.imu.accel[i] = raw[i];
        in.imu.gyro[i] = raw[3 + i];
        in.encoder.count[i] = count[i];
        in.voltage_limit_v[i] = 5.0f;
    }
    in.imu.temperature = raw[6];
    in.imu_valid = true;
    in.encoder.valid_axes = ALL_AXES;
    in.enable = enable;
    in.yaw_mode = mode == 0 ? Yaw_Mode::LOCK : Yaw_Mode::FOLLOW;
    in.rate_rads[PITCH] = rate_rads[0];
    in.rate_rads[YAW] = rate_rads[1];
    if (vehicle_wxyz) {
        in.aircraft.valid = true;
        in.aircraft.time_us = vehicle_us;
        for (int i = 0; i < 4; i++) in.aircraft.quaternion_wxyz[i] = vehicle_wxyz[i];
    }
    Stabiliser_Output o;
    s->stabiliser.step(in, o);
    constexpr double DEG = 180 / M_PI;
    const Attitude_Estimator &e = s->stabiliser.estimator();
    double *p = out;
    *p++ = e.attitude().roll_rad * DEG, *p++ = e.attitude().pitch_rad * DEG, *p++ = e.attitude().yaw_rad * DEG;
    for (float q : o.q_v) *p++ = q;
    *p++ = o.target_rad[PITCH] * DEG, *p++ = o.target_rad[YAW] * DEG;
    *p++ = e.bias_rads().x * DEG, *p++ = e.bias_rads().y * DEG, *p++ = e.bias_rads().z * DEG;
    *p++ = e.noise();
    for (uint8_t i = 0; i < 3; i++) {
        for (const Stock_Pid *l : {&s->stabiliser.angle_loop(i), &s->stabiliser.rate_loop(i)}) {
            *p++ = l->error(), *p++ = l->integral(), *p++ = l->output();
        }
    }
    state[0] = static_cast<int>(o.state), state[1] = static_cast<int>(o.mount), state[2] = static_cast<int>(o.faults);
    state[3] = static_cast<int>(o.attitude_status), state[4] = o.aided;
}
}
