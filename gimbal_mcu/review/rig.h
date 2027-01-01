#pragma once
#include <cstdio>
#include <cstring>
#include <functional>
#include "../boards/sim_a8_voltage/profile.h"
#include "../core/pointing.h"
#include "own_plant.h"
using namespace Gimbal;
constexpr double D = M_PI / 180;
inline int failures = 0;
inline void check(const char *name, bool ok, double seen = 0) { printf("%s %s (%.4g)\n", ok ? "pass" : "FAIL", name, seen); failures += !ok; }
inline double wrap(double a) { return std::remainder(a, 2 * M_PI); }
inline Command order(Mode m, uint8_t axes, uint8_t earth, double r, double p, double y, double life_s = 1, Source s = Source::VEHICLE) {
    Command c{}; c.mode = m; c.axes = axes; c.earth_axes = earth; c.source = s; c.expiry_us = uint64_t(life_s * 1e6);
    float *t = m == Mode::RATE ? c.rate_rads : c.angle_rad; t[ROLL] = float(r); t[PITCH] = float(p); t[YAW] = float(y); return c;
}
// Every program fails if one of its checks did, whatever its main returns.
struct Verdict {
    ~Verdict() { if (failures) { fflush(stdout); _Exit(1); } }
};
inline Verdict verdict;

struct Rig {
    Own::Plant plant; Pointing pointing{}; Output out{}; Pointing_Input in{}; uint64_t tick = 0;
    std::function<Own::Vehicle(double)> vehicle = [](double) { return Own::Vehicle{}; };
    std::function<void(Rig &)> tamper; bool aided = false; bool armed = false, auto_arm = true; float volts[3]{};
    Command_Result last{}; 
    static inline bool stock = false;  // run stock's estimator, heading and aid
    Timing_Rule timing;
    explicit Rig(bool inverted = false, Timing_Rule rule = Timing_Rule::FLIGHT) : timing(rule) { plant.inverted = inverted; start(); }
    void start() { Stabiliser_Config c{}; c.tick_hz = 4000; c.stock_heading = stock; c.neutral_count[ROLL] = 1330; c.neutral_count[PITCH] = 1611; c.neutral_count[YAW] = 1080;
        c.imu.accel_scale = {1, 1, 1}; c.imu.gyro_alignment = gyro_alignment(0, 0); Profile profile = sim_a8_voltage_profile; profile.timing = timing; if (!pointing.init(profile, sim_a8_voltage_gains, c)) { puts("FAIL init"); exit(2); } }
    double t() const { return double(tick) / 4000; }
    uint64_t us() const { return tick * 250; }
    void step(const Command *c = nullptr) {
        plant.step(volts, vehicle(t())); tick++; in.time_us = us(); plant.imu(in.imu.accel, in.imu.gyro); in.imu_valid = true; in.imu.temperature = 3000;
        for (int i = 0; i < 3; i++) in.encoder.count[i] = plant.count(i, i == 0 ? 1330 : i == 1 ? 1611 : 1080);
        in.encoder.valid_axes = ALL_AXES; in.calibrated_axes = ALL_AXES;
        if (aided && tick % 80 == 0) { in.aircraft.valid = true; in.aircraft.time_us = us(); plant.quaternion(in.aircraft.quaternion_wxyz); }
        if (tamper) tamper(*this);
        if (auto_arm && !armed) armed = pointing.arm(Source::VEHICLE);
        pointing.step(in, c, out);
        if (out.command_result != Command_Result::NONE) last = out.command_result;
        for (uint8_t i = 0; i < 3; i++) volts[i] = (out.enabled_axes >> i & 1) ? Pointing::q_voltage(i, out.axis[i].voltage_v) : 0;
    }
    // The firmware stands still, and the board keeps the last voltage.
    void pause(int ms) { for (int i = 0; i < 4 * ms; i++) { plant.step(volts, vehicle(t())); tick++; } }
    void send(Command c) { const uint64_t n = (tick + 1) * 250; c.receipt_us = n; c.expiry_us += n; step(&c); for (int i = 0; i < 4; i++) step(); }
    void run(double s, std::function<void()> f = nullptr) { for (long n = std::lround(s * 4000); n > 0; n--) { step(); if (f) f(); } }
    // repeat a command at 10 Hz
    void fly(double s, Command c, std::function<void()> f = nullptr) { for (long n = std::lround(s * 10); n > 0; n--) { send(c); for (int i = 0; i < 395; i++) { step(); if (f) f(); } } }
    void fly(double s) { Command c = order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0); fly(s, c); }
    Stabiliser_State state() const { return pointing.status().state; }
};
