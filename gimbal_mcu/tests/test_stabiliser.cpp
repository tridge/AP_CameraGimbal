// Tests of the estimator, kinematics, stabiliser and sensor guard.
// Usage: test_stabiliser CASE   one JSON line per check. The plant is SYNTHETIC.
#include <cstdio>
#include <cstring>

#include "stabiliser_rig.h"

using namespace Gimbal;
using Test::DEG;
using Test::Loop;

namespace {

int failures = 0;
const char *id = "";
const char *test = "";

void between(const char *name, double observed, double low, double high)
{
    const bool pass = observed >= low && observed <= high;  // NaN fails
    failures += !pass;
    printf("{\"id\":\"%s\",\"test\":\"%s\",\"check\":\"%s\",\"status\":\"%s\",\"expected\":\"%.6g to %.6g\","
           "\"tolerance\":null,\"observed\":\"%.6g\"}\n", id, test, name, pass ? "pass" : "fail", low, high, observed);
}
void below(const char *name, double observed, double limit) { between(name, observed, 0, limit); }
void equal(const char *name, double observed, double expected) { between(name, observed, expected, expected); }
void yes(const char *name, bool value) { equal(name, value, 1); }

constexpr double STATE_STABILISE = static_cast<double>(Stabiliser_State::STABILISE);
double state(const Loop &l) { return static_cast<double>(l.output.state); }

Loop flying(Sim::Plant_Config c = {}, std::function<Sim::Base_Motion(double)> base = nullptr, bool inverted = false)
{
    Loop l(c, base);
    l.inverted = inverted;
    l.plant.set_base(l.pose(0));
    l.run(2.0);
    return l;
}

void kinematics()
{
    double worst = 0, returned = 0;
    for (double roll = -50; roll <= 50; roll += 10) {
        for (double pitch = -90; pitch <= 30; pitch += 15) {
            const float joint[3] = {static_cast<float>(roll * DEG), static_cast<float>(pitch * DEG), 0.7f};
            const Joint_Trig t = joint_trig(joint);
            const double sr = std::sin(roll * DEG), cr = std::cos(roll * DEG), sp = std::sin(pitch * DEG), cp = std::cos(pitch * DEG);
            const double speed[3] = {0.5, -0.8, 1.1};  // roll, pitch, yaw joints
            const Vector3 camera = {static_cast<float>(speed[PITCH] - sr * speed[YAW]),
                                    static_cast<float>(cp * speed[ROLL] + sp * cr * speed[YAW]),
                                    static_cast<float>(cp * cr * speed[YAW] - sp * speed[ROLL])};
            float found[3];
            returned += !joint_rates(t, camera, found);
            for (int i = 0; i < 3; i++) worst = std::max(worst, std::fabs(found[i] - speed[i]));
        }
    }
    below("joint rates recovered up to 50 degrees of roll", worst, 1e-5);
    equal("no guard inside normal travel", returned, 0);
    double largest = 0;
    bool guarded = true;
    for (double roll = 61; roll < 120; roll += 0.5) {
        const float joint[3] = {static_cast<float>(roll * DEG), 0.0f, 0.0f};
        float found[3];
        guarded = guarded && !joint_rates(joint_trig(joint), {1.0f, 1.0f, 1.0f}, found);
        for (float f : found) largest = std::max<double>(largest, std::fabs(f));
    }
    yes("roll joint beyond 60 degrees is reported", guarded);
    below("rates stay bounded through 90 degrees", largest, 3.0);
}

void loop_rates()
{
    // The same continuous error at four sample rates must give the same voltage. A summed ramp
    // of N samples differs from its integral by 1/N, which is 2 percent at 1 kHz.
    double reference = 0;
    for (const float hz : {4000.0f, 1000.0f, 2000.0f, 8000.0f}) {
        Stock_Pid pid;
        pid.configure({2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, 4000.0f, hz);
        float u = 0;
        for (int k = 1; k <= static_cast<int>(hz * 0.05f); k++) u = pid.step(0.08f * static_cast<float>(k) / hz * 20.0f, 0.0f);
        if (hz == 4000.0f) reference = u;
        between("ramp response independent of sample rate", u, reference * 0.979, reference * 1.021);
    }
    for (unsigned hz : {1000U, 2000U, 4000U, 8000U}) {
        Sim::Plant_Config c;
        c.tick_hz = hz;
        c.substeps = 32000 / hz;
        c.imu_delay_ticks = c.demand_delay_ticks = hz >= 4000 ? 1 : 0;
        c.torque_nm_per_v = {2e-3, 2e-3, 2e-3};
        Loop l = flying(c);
        equal("stabilises at this tick rate", state(l), STATE_STABILISE);
        l.stabiliser.command_angle(-0.5f, 0.3f);
        l.run(2.0);
        between("pitch reached", l.pitch_deg(), -0.5 / DEG - 0.5, -0.5 / DEG + 0.5);
        between("yaw joint reached", l.plant.joint_rad()[YAW] / DEG, 0.3 / DEG - 1, 0.3 / DEG + 1);
    }
}

void imu()
{
    Stabiliser_Config c = Sim::Gimbal_Plant::controller_config(4000);
    c.imu.accel_offset = {10, -20, 30};
    c.imu.accel_scale = {1.01f, 0.99f, 1.02f};
    c.imu.gyro_offset = {5, -6, 7};
    static const float table[3][3] = {{1, 2, 3}, {4, 5, 6}, {100, 200, 300}};
    c.imu.gyro_offset_table = table;
    c.imu.gyro_offset_entries = 3;
    Imu_Filter f;
    yes("calibration accepted", f.configure(c.imu, 4000));
    Imu_Raw raw{{1000, 2000, -3000}, {655, 1311, -1966}, 0};  // sensor axes
    for (int i = 0; i < 2000; i++) f.update(raw);
    f.refresh_offset();
    for (int i = 0; i < 2000; i++) f.update(raw);
    between("accel X is sensor X", f.accel_g().x, (1000 - 10) * 1.01 / 4096 - 1e-5, (1000 - 10) * 1.01 / 4096 + 1e-5);
    between("accel Y is minus sensor Z", f.accel_g().y, (3000 + 20) * 0.99 / 4096 - 1e-5, (3000 + 20) * 0.99 / 4096 + 1e-5);
    between("accel Z is sensor Y", f.accel_g().z, (2000 - 30) * 1.02 / 4096 - 1e-5, (2000 - 30) * 1.02 / 4096 + 1e-5);
    const double unit = DEG / 65.536;  // 25 C uses the last table entry
    between("gyro X with offsets", f.gyro_rads().x, (655 - 105) * unit - 1e-5, (655 - 105) * unit + 1e-5);
    between("gyro Y with offsets", f.gyro_rads().y, (1966 - 194) * unit - 1e-5, (1966 - 194) * unit + 1e-5);
    between("gyro Z with offsets", f.gyro_rads().z, (1311 - 307) * unit - 1e-5, (1311 - 307) * unit + 1e-5);
    Imu_Raw spike = raw;
    spike.gyro[0] = 20000;
    const float before = f.gyro_rads().x;
    f.update(spike);
    between("one wild gyro sample is dropped", f.gyro_rads().x - before, -1e-5, 1e-5);

    Low_Pass low;
    low.configure(4000, 300);
    double peak = 0;
    for (int k = 0; k < 4000; k++) {
        const float y = low.apply(static_cast<float>(std::sin(2 * M_PI * 300 * k / 4000.0 + 0.1)));
        if (k > 2000) peak = std::max<double>(peak, std::fabs(y));
    }
    between("gyro filter is -3 dB at 300 Hz", peak, 0.69, 0.72);

    Stabiliser s;
    Stabiliser_Config bad = c;
    bad.tick_hz = 3000;
    yes("unsupported tick rate rejected", !s.init(bad));
    bad = c, bad.neutral_count[1] = 4096;
    yes("neutral outside the encoder rejected", !s.init(bad));
    bad = c, bad.imu.accel_scale.y = 0;
    yes("erased accelerometer scale rejected", !s.init(bad));
    bad = c, bad.imu.gyro_offset.x = NAN;
    yes("non-finite calibration rejected", !s.init(bad));
    bad = c, bad.imu.gyro_offset_entries = 0;
    yes("table without a length rejected", !s.init(bad));
    Stabiliser_Output o;
    Stabiliser_Input in{};
    in.enable = true;
    s.step(in, o);
    yes("an unconfigured stabiliser gives no voltage", o.q_v[0] == 0 && o.q_v[1] == 0 && o.q_v[2] == 0 && o.faults);
}

Vector3 tilted(double pitch_deg, double g = 1)
{
    return {0, static_cast<float>(g * std::sin(pitch_deg * DEG)), static_cast<float>(g * std::cos(pitch_deg * DEG))};
}

void estimator()
{
    Attitude_Estimator e;
    e.reset();
    yes("no attitude claimed at reset", !e.valid());
    int ms = 0;
    for (; !e.valid() && ms < 5000; ms++) e.update(tilted(20), {}, ms ? 0.001f : 0.0f, nullptr);
    between("valid after start, ms", ms, 200, 450);
    between("pitch when first valid", e.attitude().pitch_rad / DEG, 19.9, 20.1);

    e.reset();
    bool claimed = false;
    for (int k = 0; k < 5000; k++) {  // swinging in free air: gravity is not visible
        e.update({static_cast<float>(0.8 * std::sin(k * 0.01)), 0.3f, 0.4f}, {2.0f, 0, 0}, 0.001f, nullptr);
        claimed = claimed || e.valid();
    }
    yes("no claim while shaken from the start", !claimed);
    e.reset();
    for (int k = 0; k < 5000; k++) {
        e.update({0, 0, 0}, {}, 0.001f, nullptr);
        claimed = claimed || e.valid();
    }
    yes("no claim without gravity", !claimed);

    e.reset();
    for (int k = 0; k < 12000; k++) e.update(tilted(5), {0.02f, 0, 0}, 0.001f, nullptr);
    // 0.02 rad/s over a 0.67 s filter leans gravity by 0.0134 rad. Times 0.02 x 1.05 x 12 s: 0.0034.
    between("gyro bias on X moves as designed", e.bias_rads().x, -0.0042, -0.0028);
    const float pitch = e.attitude().pitch_rad;
    int coast = 0, lost = 0;
    for (int k = 0; k < 70000 && !lost; k++) {
        e.update(tilted(30, 1.3), {-e.bias_rads().x, 0, 0}, 0.001f, nullptr);
        if (k == 1000) between("1.3 g is not gravity", (e.attitude().pitch_rad - pitch) / DEG, -0.5, 0.5);
        coast += e.status() == Attitude_Status::COASTING;
        if (e.status() == Attitude_Status::LOST) lost = k;
    }
    between("lost after coasting for, ms", lost, 59900, 60300);
    yes("coasting reported meanwhile", coast > 59000);

    e.reset();
    double largest = 0;
    for (int k = 0; k < 60000; k++) {
        e.update(tilted(0), {0.3f, 0, 0}, 0.001f, nullptr);
        largest = std::max<double>(largest, std::fabs(e.bias_rads().x));
    }
    below("bias stays inside 3.5 deg/s", largest, 0.0610866);
    e.update({NAN, 0, 1}, {}, 0.001f, nullptr);
    yes("a non-finite sample clears validity", !e.valid() && std::isfinite(e.attitude().pitch_rad));
    for (int k = 0; k < 500; k++) e.update(tilted(3), {}, 0.001f, nullptr);
    yes("and the estimate returns", e.valid() && std::fabs(e.attitude().pitch_rad / DEG - 3) < 0.2);
}

void aiding()
{
    const auto bank = [](double) { Sim::Base_Motion m; m.angle_rad = {8 * DEG, -5 * DEG, 1.0}; return m; };
    for (bool inverted : {false, true}) {
        Loop l({}, bank);
        l.inverted = inverted;
        l.plant.set_base(l.pose(0));
        l.vehicle_hz = 50;
        l.run(3.0);
        yes("50 messages per second aid", l.output.aided);
        equal("stabilised with aiding", state(l), STATE_STABILISE);
        below("camera level, degrees", std::max(std::fabs(l.roll_deg()), std::fabs(l.pitch_deg())), 0.5);
        // A wrong accelerometer must not matter while the vehicle gives gravity.
        l.plant.config().accel_noise_g = 0.003;
        l.tamper = [](Loop &x) { x.input.imu.accel[0] = static_cast<int16_t>(x.input.imu.accel[0] + 800); };
        l.run(3.0);
        below("still level with a 0.2 g false acceleration", std::max(std::fabs(l.roll_deg()), std::fabs(l.pitch_deg())), 0.6);
        l.tamper = nullptr;
        const uint64_t stop = l.tick;
        l.vehicle_hz = 0;
        while (l.output.aided && l.tick < stop + 8000) l.step();
        between("aiding ends after loss, ms", static_cast<double>(l.tick - stop) / 4, 250, 325);
    }
    Loop slow({}, bank);
    slow.vehicle_hz = 10;
    bool aided = false;
    slow.run(4.0, [&] { aided = aided || slow.output.aided; });
    yes("10 messages per second do not aid", !aided);

    const struct { const char *name; std::function<void(Loop &)> edit; } bad[] = {
        {"repeated record", [](Loop &l) { l.input.aircraft.time_us = std::min<uint64_t>(l.input.aircraft.time_us, 100000); }},
        {"future record", [](Loop &l) { l.input.aircraft.time_us = l.input.time_us + 1; }},
        {"stale record", [](Loop &l) { l.input.aircraft.time_us = l.input.time_us > 400000 ? l.input.time_us - 400000 : 0; }},
        {"invalid flag", [](Loop &l) { l.input.aircraft.valid = false; }},
        {"wrong length", [](Loop &l) { l.input.aircraft.quaternion_wxyz[0] = 2; }},
        {"not a number", [](Loop &l) { l.input.aircraft.quaternion_wxyz[2] = NAN; }},
    };
    for (const auto &b : bad) {
        Loop l({}, bank);
        l.vehicle_hz = 50;
        l.tamper = b.edit;
        bool used = false;
        l.run(2.5, [&] { used = used || l.output.aided; });
        yes(b.name, !used);
        equal("stabilised without it", state(l), STATE_STABILISE);
    }
}

void modes()
{
    for (bool inverted : {false, true}) {
        const auto base = [](double t) {
            Sim::Base_Motion m;
            const double r = std::clamp(t - 2.5, 0.0, 1.0), p = std::clamp(t - 3.5, 0.0, 1.0), y = std::clamp(t - 4.5, 0.0, 1.0);
            m.angle_rad = {10 * DEG * r, -10 * DEG * p, 20 * DEG * y};
            return m;
        };
        Loop l({}, base);
        l.inverted = inverted;
        l.plant.set_base(l.pose(0));
        bool early = false;
        double first = 0;
        l.run(2.0, [&] {
            early = early || (l.output.state != Stabiliser_State::CENTRE && l.output.state != Stabiliser_State::OFF &&
                              l.output.attitude_status != Attitude_Status::VALID);
            if (!first && l.output.state == Stabiliser_State::STABILISE) first = l.time_s();
        });
        yes("attitude loops never run on an unproven attitude", !early);
        between("stabilised after, s", first, 0.7, 1.2);
        equal("mounting", static_cast<double>(l.output.mount), inverted ? 2 : 1);
        l.input.yaw_mode = Yaw_Mode::LOCK;
        l.run(0.4);
        const double heading = l.plant.camera().yaw_rad / DEG;
        double roll = 0, pitch = 0, yaw = 0;
        l.run(3.5, [&] {
            roll = std::max(roll, std::fabs(l.roll_deg()));
            pitch = std::max(pitch, std::fabs(l.pitch_deg()));
            yaw = std::max(yaw, std::fabs(std::remainder(l.plant.camera().yaw_rad / DEG - heading, 360)));
        });
        below("lock: roll error while the base tilts, deg", roll, 0.5);
        below("lock: pitch error", pitch, 0.5);
        below("lock: heading error", yaw, 1.0);
        between("lock: yaw joint took the turn, deg", std::fabs(l.plant.joint_rad()[YAW] / DEG), 17, 23);

        yes("recentre accepted", l.stabiliser.recentre());
        l.run(2.5);
        between("recentred yaw joint, deg", l.plant.joint_rad()[YAW] / DEG, -1, 1);
        yes("angle command accepted", l.stabiliser.command_angle(-1.2f, -0.6f));
        double fastest = 0, last = l.output.target_rad[PITCH];
        l.run(3.0, [&] {
            fastest = std::max(fastest, std::fabs(l.output.target_rad[PITCH] - last));
            last = l.output.target_rad[PITCH];
        });
        between("slew at 75 deg/s", fastest / DEG * 500, 74, 76);
        between("pitch target held", l.pitch_deg(), -1.2 / DEG - 0.5, -1.2 / DEG + 0.5);
        between("yaw joint target held", l.plant.joint_rad()[YAW] / DEG, -0.6 / DEG - 1, -0.6 / DEG + 1);
        yes("slew reported complete", !l.output.moving);

        const double from = l.pitch_deg();
        l.input.rate_rads[PITCH] = static_cast<float>((inverted ? -30 : 30) * DEG);
        l.run(1.5);
        const double moved = l.pitch_deg() - from;
        between("30 deg/s for 1.5 s, less the input filter", moved, 41, 46);
        l.input.rate_rads[PITCH] = static_cast<float>((inverted ? -75 : 75) * DEG);
        l.run(3.0);
        below("pitch stops at its upper limit, deg", l.pitch_deg(), 25.5);
        l.input.rate_rads[PITCH] = 0;
        l.run(0.5);
        const double rest = l.pitch_deg();
        l.run(0.5);
        between("a zero rate stops the camera", l.pitch_deg() - rest, -0.1, 0.1);

        l.input.enable = false;
        l.step();
        l.step();
        yes("disable removes the voltage at once", l.output.q_v[0] == 0 && l.output.q_v[1] == 0 && l.output.q_v[2] == 0);
        l.input.enable = true;
        l.run(4.0);
        equal("stabilises again after enable", state(l), STATE_STABILISE);
        equal("no sensor fault in all of this", l.output.faults, 0);
    }
    yes("non-finite angle refused", !Loop({}).stabiliser.command_angle(NAN, 0));
}

void follow()
{
    for (double rate : {5.0, 30.0, 90.0}) {
        const auto base = [rate](double t) {
            Sim::Base_Motion m;  // a turn with very little turbulence
            const double s = std::max(t - 2.0, 0.0);
            m.angle_rad = {0.05 * DEG * std::sin(5 * t), 0.05 * DEG * std::sin(7 * t), rate * DEG * (s > 1 ? s - 0.5 : s * s / 2) + 0.02 * DEG * std::sin(6 * t)};
            return m;
        };
        Sim::Plant_Config c;
        c.coulomb_nm[YAW] = 8e-4;
        Loop l = flying(c, base);
        l.run(12.0);
        equal("no fault in a long steady turn", l.output.faults, 0);
        equal("still stabilised", state(l), STATE_STABILISE);
        between("camera follows, joint lag in deg", std::fabs(l.plant.joint_rad()[YAW] / DEG), 0, 40);
    }
}

void still()
{
    // A really still camera with an unusually quiet IMU that updates at 1 kHz.
    Sim::Plant_Config c;
    c.gyro_noise_degs = 0.4 / 65.536;
    c.accel_noise_g = 0.4 / 4096;
    c.coulomb_nm = {3e-3, 3e-3, 3e-3};
    c.camera_moment_kgm = {0, 0, 0};
    Loop l(c);
    Imu_Raw held{};
    l.tamper = [&held](Loop &x) {
        if (x.tick % 4 == 1) held = x.input.imu;
        x.input.imu = held;
    };
#ifdef __SANITIZE_ADDRESS__
    l.run(10.0);  // memory checks only, the optimised build runs the full minute
#else
    l.run(60.0);
#endif
    equal("no fault without movement", l.output.faults, 0);
    equal("stabilised all along", state(l), STATE_STABILISE);
    l.input.yaw_mode = Yaw_Mode::LOCK;
    l.run(20.0);
    equal("nor with the heading locked", l.output.faults, 0);
}

double stop_ms(Loop &l, const std::function<void(Loop &)> &edit, double limit_s, uint32_t *faults)
{
    l.tamper = edit;
    const uint64_t start = l.tick;
    while (!l.output.faults && l.tick < start + static_cast<uint64_t>(limit_s * l.tick_hz)) l.step();
    *faults = l.output.faults;
    double later = 0;
    const double ms = static_cast<double>(l.tick - start) * 1000 / l.tick_hz;
    l.run(0.5, [&] { for (float q : l.output.q_v) later = std::max<double>(later, std::fabs(q)); });
    equal("voltage stays zero afterwards", later, 0);
    return ms;
}

void faults()
{
    const auto shake = [](double t) {
        Sim::Base_Motion m;
        m.angle_rad = {3 * DEG * std::sin(5 * t), 3 * DEG * std::sin(8 * t), 3 * DEG * std::sin(4 * t)};
        return m;
    };
    Imu_Raw held{};
    bool taken = false;
    const auto freeze = [&](Loop &l) {
        if (!taken) held = l.input.imu;
        taken = true;
        l.input.imu = held;
    };
    const auto bit = sensor_fault_bit;
    const struct { const char *name; std::function<void(Loop &)> edit; double limit_ms; uint32_t expected; } cases[] = {
        {"IMU reads all zero", [](Loop &l) { l.input.imu = {}; }, 5, bit(Sensor_Fault::IMU_READ)},
        {"IMU reads all ones", [](Loop &l) { l.input.imu = {{-1, -1, -1}, {-1, -1, -1}, -1}; }, 5, bit(Sensor_Fault::IMU_READ)},
        {"IMU driver reports failure", [](Loop &l) { l.input.imu_valid = false; }, 5, bit(Sensor_Fault::IMU_READ)},
        {"IMU repeats its last sample", freeze, 50.5, bit(Sensor_Fault::IMU_STUCK)},
        {"one gyro axis stuck", [](Loop &l) { l.input.imu.gyro[1] = 12; }, 250.5, bit(Sensor_Fault::IMU_STUCK)},
        {"gyro at its rail", [](Loop &l) { l.input.imu.gyro[0] = static_cast<int16_t>(32760 + (l.tick & 3)); }, 250, bit(Sensor_Fault::IMU_SATURATED)},
        {"accelerometer at its rail", [](Loop &l) { l.input.imu.accel[2] = static_cast<int16_t>(-32768 + (l.tick & 3)); }, 100, bit(Sensor_Fault::IMU_SATURATED)},
        {"accelerometer without gravity", [](Loop &l) { for (int16_t &a : l.input.imu.accel) a = static_cast<int16_t>(a / 8); }, 1100, bit(Sensor_Fault::IMU_IMPLAUSIBLE)},
        {"encoder driver reports failure", [](Loop &l) { l.input.encoder.valid_axes = axis_bit(ROLL) | axis_bit(YAW); }, 5, bit(Sensor_Fault::ENCODER_READ)},
        {"encoder count out of range", [](Loop &l) { l.input.encoder.count[YAW] = 0xFFFF; }, 5, bit(Sensor_Fault::ENCODER_READ)},
        {"encoder reads 4095", [](Loop &l) { l.input.encoder.count[PITCH] = 4095; }, 2, bit(Sensor_Fault::ENCODER_JUMP)},
        {"encoder jumps 90 degrees", [](Loop &l) { l.input.encoder.count[ROLL] = static_cast<uint16_t>((l.input.encoder.count[ROLL] + 1024) % 4096); }, 2, bit(Sensor_Fault::ENCODER_JUMP)},
    };
    for (const auto &c : cases) {
        test = c.name;
        Loop l = flying({}, shake);
        equal("stabilised first", state(l), STATE_STABILISE);
        uint32_t seen = 0;
        taken = false;
        below("voltage removed within, ms", stop_ms(l, c.edit, 3, &seen), c.limit_ms);
        yes("cause", (seen & c.expected) != 0);
        l.tamper = nullptr;
        l.run(0.5);
        yes("latched after the sensor recovers", l.output.faults != 0);
        l.stabiliser.clear_faults();
        l.run(4.0);
        equal("stabilises after a clear", state(l), STATE_STABILISE);
    }

}

void stuck()
{
    uint16_t count = 0;
    bool taken = false;
    const auto bit = sensor_fault_bit;
    const auto tremble = [](double t) {
        Sim::Base_Motion m;
        m.angle_rad = {3 * DEG * std::sin(5 * t), 3 * DEG * std::sin(8 * t), 3 * DEG * std::sin(4 * t)};
        return m;
    };
    // A stuck encoder shows only when its joint ought to move.
    for (int axis : {PITCH, YAW}) {
        test = axis == PITCH ? "pitch encoder stuck, then commanded" : "yaw encoder stuck, then commanded";
        Loop l = flying();
        l.input.yaw_mode = Yaw_Mode::LOCK;
        l.run(0.2);
        taken = false;
        const auto stick = [&taken, &count, axis](Loop &x) {
            if (!taken) count = x.input.encoder.count[axis];
            taken = true;
            x.input.encoder.count[axis] = count;
        };
        l.tamper = stick;
        l.run(1.0);
        l.stabiliser.command_angle(axis == PITCH ? -0.8f : 0.0f, axis == YAW ? 0.8f : 0.0f);
        uint32_t seen = 0;
        below("voltage removed within, ms", stop_ms(l, stick, 3, &seen), 800);
        yes("cause", (seen & bit(Sensor_Fault::ENCODER_STUCK)) != 0);
    }
    {
        test = "yaw encoder stuck off centre in follow";
        Loop l = flying();
        l.tamper = [](Loop &x) { x.input.encoder.count[YAW] = static_cast<uint16_t>(Sim::Gimbal_Plant::NEUTRAL[YAW] + 60 - (x.tick < 9000 ? (9000 - x.tick) * 60 / 1000 : 0)); };
        uint32_t seen = 0;
        const double ms = stop_ms(l, l.tamper, 60, &seen);
        between("camera turned by itself before the stop, deg", std::fabs(l.plant.joint_rad()[YAW] / DEG), 0, 40);
        yes("cause", (seen & bit(Sensor_Fault::ENCODER_STUCK)) != 0);
        between("voltage removed within, ms", ms, 0, 20000);
    }
    {
        test = "pitch encoder stuck while centring";
        Loop l({});
        uint32_t seen = 0;
        const double ms = stop_ms(l, [](Loop &x) { x.input.encoder.count[PITCH] = 1611 + 300; }, 3, &seen);
        below("voltage removed within, ms", ms, 1200);
        yes("cause", (seen & bit(Sensor_Fault::ENCODER_STUCK)) != 0);
    }
    {
        test = "vehicle attitude contradicts the accelerometer";
        Loop l({});
        l.vehicle_hz = 50;
        l.run(3.0);
        uint32_t seen = 0;
        const float s = std::sin(0.3f), c = std::cos(0.3f);  // 34 degrees of roll
        below("voltage removed within, ms", stop_ms(l, [s, c](Loop &x) {
            const float q[4] = {c, s, 0, 0};
            std::copy(q, q + 4, x.input.aircraft.quaternion_wxyz);
        }, 3, &seen), 1100);
        yes("cause", (seen & bit(Sensor_Fault::GRAVITY_MISMATCH)) != 0);
    }
    for (const int64_t shift : {int64_t{0}, int64_t{-500}, int64_t{20000}}) {
        test = "clock repeats, goes back or pauses";
        Loop l = flying();
        const uint64_t last = l.input.time_us;
        l.tamper = [last, shift](Loop &x) { x.input.time_us = static_cast<uint64_t>(static_cast<int64_t>(last) + shift); };
        l.step();
        yes("stops in the same tick", l.output.faults == bit(Sensor_Fault::TIMING) && l.output.q_v[PITCH] == 0);
    }
    {
        test = "single bad samples";
        Loop l = flying({}, tremble);
        l.tamper = [](Loop &x) {
            if (x.tick % 200 == 0) x.input.imu = {};
            if (x.tick % 200 == 50) x.input.encoder.count[PITCH] = 4095;
            if (x.tick % 200 == 100) x.input.encoder.valid_axes = 0;
        };
        l.run(5.0);
        equal("are ridden through", l.output.faults, 0);
        below("with little effect, deg", std::fabs(l.pitch_deg()), 1.0);
    }
}

void limits()
{
    Stock_Pid pid;
    pid.configure({2.0f, 0.1f, 1.0f, 4.5f, 5.0f}, 4000, 4000);
    for (int k = 0; k < 4000; k++) pid.step(1, 0, 0.4f);
    below("nothing is stored up behind a limit, V", pid.integral(), 0.40001);
    pid.step(0, 0);
    pid.step(0, 0);
    below("so the output is small after release, V", std::fabs(pid.output()), 0.40001);
    for (int axis : {ROLL, PITCH, YAW}) {
        Loop l = flying();
        // A hand holds the axis off target while the controller cuts the demand to 0.4 V.
        Sim::Vec push{};
        push[axis] = axis == ROLL ? 0.02 : -0.02;
        l.plant.disturb(push);
        l.run(0.03);
        push[axis] /= 5;
        l.plant.disturb(push);
        for (float &limit : l.input.voltage_limit_v) limit = 0.4f;
        double largest = 0;
        l.run(3.0, [&] { for (float q : l.output.q_v) largest = std::max<double>(largest, std::fabs(q)); });
        below("a reduced limit is respected, V", largest, 0.40001);
        l.plant.disturb({});
        for (float &limit : l.input.voltage_limit_v) limit = 5.0f;
        double speed = 0, step = 0;
        float last[3];
        std::copy(l.output.q_v, l.output.q_v + 3, last);
        long n = 0;
        l.run(4.0, [&] {
            for (int i = 0; i < 3; i++) {
                speed = std::max(speed, std::fabs(l.plant.joint_rads()[i]) / DEG);
                if (n < 40) step = std::max<double>(step, std::fabs(l.output.q_v[i] - last[i]));
            }
            n++;
        });
        below("voltage within 10 ms of release moves by, V", step, 0.9);
        below("release moves the joint at most at, deg/s", speed, 300);
        equal("stabilised again", state(l), STATE_STABILISE);
        below("level again, deg", std::max(std::fabs(l.roll_deg()), std::fabs(l.pitch_deg())), 0.6);
        equal("without a fault", l.output.faults, 0);
    }
    Loop l = flying();
    for (float &limit : l.input.voltage_limit_v) limit = NAN;
    l.step();
    yes("a non-finite limit means no voltage", l.output.q_v[0] == 0 && l.output.q_v[1] == 0 && l.output.q_v[2] == 0);
}

const struct { const char *name, *id; void (*run)(); } CASES[] = {
    {"kinematics", "STAB-KINEMATICS", kinematics}, {"rates", "STAB-RATES", loop_rates}, {"imu", "STAB-IMU", imu},
    {"estimator", "STAB-ESTIMATOR", estimator},    {"aiding", "STAB-AIDING", aiding},   {"modes", "STAB-MODES", modes},
    {"follow", "STAB-FALSE-TRIP", follow},         {"still", "STAB-FALSE-TRIP", still}, {"faults", "STAB-FAULT", faults},
    {"stuck", "STAB-FAULT", stuck},                {"limits", "STAB-LIMIT", limits},
};

}  // namespace

int main(int argc, char **argv)
{
    bool found = false;
    for (const auto &c : CASES) {
        if (argc == 2 && strcmp(argv[1], c.name)) continue;
        found = true;
        id = c.id;
        test = c.name;
        c.run();
    }
    return !found || failures ? 1 : 0;
}
