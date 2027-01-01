// ArduPilot's messages through the links, the controller and the stabiliser to a camera.
// Usage: test_pointing CASE               one JSON line per check
//        test_pointing sweep FIRST COUNT     one JSON line per random plant
//        test_pointing reversed FIRST COUNT  the same with a reversed motor
// The plant is SYNTHETIC.
//
// The senders below follow ArduPilot 87b13f301d, AP_Mount_MAVLink.cpp and AP_Mount_Siyi.cpp:
// same fields, flags, sentinels and rates. Errors are measured between true directions in
// the earth frame, computed here without any code under test.
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#include "../boards/sim_a8_voltage/profile.h"
#include "../core/pointing.h"
#include "../protocols/adapter.h"
#include "../protocols/link.h"
#include "../protocols/mavlink_device.h"
#include "../protocols/wire.h"
#include "../sim/gimbal_plant.h"
#include "random_plant.h"

using namespace Gimbal;
namespace P = Gimbal::Protocol;

namespace {

constexpr double DEG = M_PI / 180.0;
int failures = 0;
const char *id = "";
std::string test;

void between(const char *name, double observed, double low, double high)
{
    const bool pass = observed >= low && observed <= high;
    failures += !pass;
    printf("{\"id\":\"%s\",\"test\":\"%s\",\"check\":\"%s\",\"status\":\"%s\",\"expected\":\"%.6g to %.6g\","
           "\"tolerance\":null,\"observed\":\"%.6g\"}\n", id, test.c_str(), name, pass ? "pass" : "fail", low, high, observed);
}
void below(const char *name, double observed, double limit) { between(name, observed, 0, limit); }
void yes(const char *name, bool value) { between(name, value, 1, 1); }
void result(const char *name, Command_Result observed, Command_Result expected)
{
    between(name, static_cast<double>(observed), static_cast<double>(expected), static_cast<double>(expected));
}

using V3 = std::array<double, 3>;
double dot(const V3 &a, const V3 &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
double angle_deg(const V3 &a, const V3 &b) { return std::acos(std::clamp(dot(a, b), -1.0, 1.0)) / DEG; }

struct View {
    V3 forward, right;  // north, east, down
};
// As ArduPilot defines it: yaw, pitch, roll from north-east-down to forward-right-down.
View wanted(double roll, double pitch, double yaw)
{
    const double cr = cos(roll), sr = sin(roll), cp = cos(pitch), sp = sin(pitch), cy = cos(yaw), sy = sin(yaw);
    return {{cp * cy, cp * sy, -sp}, {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, sr * cp}};
}

enum class Driver { MAVLINK, SIYI };

struct Flight {
    Sim::Gimbal_Plant plant;
    Pointing pointing{};
    P::Link link;
    P::Reporter reporter{};
    Output output{};
    std::function<Sim::Base_Motion(double)> base;
    std::function<void(Flight &)> tamper = nullptr;  // edits the input before each step
    std::function<void(Flight &)> autopilot = nullptr;  // called at send_hz
    Pointing_Input input{};
    Driver driver;
    unsigned attitude_hz, send_hz;
    bool inverted, removed = false;
    uint64_t tick = 0, now_us = 0;
    uint8_t sequence = 0;
    uint16_t siyi_sequence = 1;
    bool has_direct = false, quiet = false;  // quiet: the link is heard no more
    Command direct{};  // given to the next tick, whatever the link has
    P::Status status{};
    Command_Result last = Command_Result::NONE;
    uint32_t refused = 0;
    int siyi_mode = -1;
    double peak_speed = 0;  // of the camera, deg/s, since reset by a test
    View previous{};

    static P::Config config()
    {
        P::Config c;
        c.listen_us = 0;  // one vehicle, and targets sooner than any autopilot sends them
        c.stabilised = true;
        return c;
    }
    static Profile profile()
    {
        Profile p = sim_a8_voltage_profile;
        return p;
    }

    Flight(Driver kind, bool upside_down, std::function<Sim::Base_Motion(double)> motion = nullptr, Sim::Plant_Config c = {})
        : plant(c), link(config()), base(std::move(motion)), driver(kind), attitude_hz(kind == Driver::SIYI ? 10 : 50),
          send_hz(kind == Driver::SIYI ? 50 : 10), inverted(upside_down)
    {
        if (!pointing.init(profile(), sim_a8_voltage_gains, Sim::Gimbal_Plant::controller_config(4000))) abort();
        plant.set_base(pose(0));
        previous = camera();
    }

    double time_s() const { return static_cast<double>(tick) / 4000; }
    Sim::Base_Motion pose(double t) const
    {
        Sim::Base_Motion m = base ? base(t) : Sim::Base_Motion{};
        if (inverted) m.angle_rad[ROLL] += M_PI;
        return m;
    }
    V3 vehicle_rpy() const
    {
        const Attitude a = plant.vehicle(now_us, inverted);
        const double w = a.quaternion_wxyz[0], x = a.quaternion_wxyz[1], y = a.quaternion_wxyz[2], z = a.quaternion_wxyz[3];
        return {atan2(2 * (w * x + y * z), 1 - 2 * (x * x + y * y)), asin(std::clamp(2 * (w * y - z * x), -1.0, 1.0)),
                atan2(2 * (w * z + x * y), 1 - 2 * (y * y + z * z))};
    }
    View camera() const
    {
        const Euler e = plant.camera();  // east-north-up from right-forward-up: yaw, roll about Y, pitch about X
        const double cr = cos(e.roll_rad), sr = sin(e.roll_rad), cp = cos(e.pitch_rad), sp = sin(e.pitch_rad);
        const double cy = cos(e.yaw_rad), sy = sin(e.yaw_rad);
        const V3 forward = {cy * sr * sp - sy * cp, sy * sr * sp + cy * cp, cr * sp};  // east, north, up
        const double side = inverted ? -1 : 1;  // the camera hangs the other way up
        const V3 right = {side * cy * cr, side * sy * cr, -side * sr};
        return {{forward[1], forward[0], -forward[2]}, {right[1], right[0], -right[2]}};
    }
    double joint_deg(uint8_t axis) const { return plant.joint_rad()[axis] / DEG; }

    void bytes(const uint8_t *data, size_t size)
    {
        for (size_t i = 0; i < size; i++) link.receive_external(data[i], now_us);
    }
    void mavlink(uint32_t message, const uint8_t *payload, size_t size)
    {
        uint8_t packet[128];
        bytes(packet, P::build_mavlink2(packet, sizeof(packet), sequence++, 1, 1, message, payload, size));
    }
    void siyi(uint8_t opcode, const uint8_t *payload, size_t size)
    {
        uint8_t packet[64];
        bytes(packet, P::build_siyi(packet, sizeof(packet), 1, siyi_sequence++, opcode, payload, size));
    }

    // AP_Mount_MAVLink::send_target_angles and send_target_rates.
    void mavlink_target(const float q[4], const float rates[3], bool earth_frame, uint16_t extra = 0)
    {
        uint8_t payload[32]{};
        for (int i = 0; i < 4; i++) P::put_float(payload + 4 * i, q[i]);
        for (int i = 0; i < 3; i++) P::put_float(payload + 16 + 4 * i, rates[i]);
        P::put_u16(payload + 28, static_cast<uint16_t>((earth_frame ? 4 | 8 | 16 : 0) | extra));
        payload[30] = 1;
        payload[31] = 154;
        mavlink(284, payload, sizeof(payload));
    }
    void mavlink_angles(double roll, double pitch, double yaw, bool earth_frame, uint16_t extra = 0)
    {
        const double cr = cos(roll / 2), sr = sin(roll / 2), cp = cos(pitch / 2), sp = sin(pitch / 2), cy = cos(yaw / 2), sy = sin(yaw / 2);
        const float q[4] = {static_cast<float>(cr * cp * cy + sr * sp * sy), static_cast<float>(sr * cp * cy - cr * sp * sy),
                            static_cast<float>(cr * sp * cy + sr * cp * sy), static_cast<float>(cr * cp * sy - sr * sp * cy)};
        const float none[3] = {NAN, NAN, NAN};
        mavlink_target(q, none, earth_frame, extra);
    }
    void mavlink_rates(double roll, double pitch, double yaw, bool earth_frame)
    {
        const float q[4] = {NAN, NAN, NAN, NAN};
        const float rates[3] = {static_cast<float>(roll), static_cast<float>(pitch), static_cast<float>(yaw)};
        mavlink_target(q, rates, earth_frame);
    }
    // AP_Mount_Siyi::rotate_gimbal, whose mode is sent only when it changes.
    void siyi_rotate(double pitch_scalar, double yaw_scalar, bool earth_frame)
    {
        if (siyi_mode != earth_frame) {
            const uint8_t function = earth_frame ? 3 : 4;
            siyi(0x0C, &function, 1);
            siyi_mode = earth_frame;
        }
        const uint8_t rates[2] = {static_cast<uint8_t>(static_cast<int8_t>(std::clamp(yaw_scalar, -100.0, 100.0))),
                                  static_cast<uint8_t>(static_cast<int8_t>(std::clamp(pitch_scalar, -100.0, 100.0)))};
        siyi(0x07, rates, 2);
    }
    // AP_Mount_Siyi::send_target_angles: a proportional loop around the reported pose.
    void siyi_angles(double pitch, double yaw, bool earth_frame)
    {
        const Pointing_Status &s = pointing.status();
        double yaw_bf = earth_frame ? std::remainder(yaw - vehicle_rpy()[2], 2 * M_PI) : yaw;
        if (fabs(yaw_bf) > 135 * DEG) {
            yaw_bf = std::clamp(yaw_bf, -135 * DEG, 135 * DEG);
            earth_frame = false;
        }
        siyi_rotate(100 * 1.5 * (pitch - s.angle_rad[PITCH]) / (90 * DEG), 100 * 1.5 * (yaw_bf - s.angle_rad[YAW]) / (90 * DEG), earth_frame);
    }
    void angles(double pitch, double yaw, bool earth_frame)
    {
        driver == Driver::SIYI ? siyi_angles(pitch, yaw, earth_frame) : mavlink_angles(0, pitch, yaw, earth_frame);
    }

    void send_attitude()
    {
        const V3 rpy = vehicle_rpy();
        if (driver == Driver::SIYI) {  // send_attitude_position
            uint8_t payload[28]{};
            for (int i = 0; i < 3; i++) P::put_float(payload + 4 + 4 * i, static_cast<float>(rpy[i]));
            siyi(0x22, payload, sizeof(payload));
        } else {  // AUTOPILOT_STATE_FOR_GIMBAL_DEVICE
            uint8_t payload[53]{};
            const Attitude a = plant.vehicle(now_us, inverted);
            for (int i = 0; i < 4; i++) P::put_float(payload + 8 + 4 * i, a.quaternion_wxyz[i]);
            payload[51] = 1;
            payload[52] = 154;
            mavlink(286, payload, sizeof(payload));
        }
    }

    void step()
    {
        float q_v[3]{};
        for (uint8_t i = 0; i < 3; i++) {
            q_v[i] = Pointing::q_voltage(i, output.axis[i].voltage_v);
            if (removed) {  // the same motors only hold the joints where the encoders had them at the start
                static const double sign[3] = {-1, 1, 1};
                q_v[i] = static_cast<float>(sign[i] * std::clamp(40 * plant.joint_rad()[i] + 2 * plant.joint_rads()[i], -5.0, 5.0));
            }
        }
        plant.step(q_v, pose(time_s()));
        tick++;
        now_us = tick * 250;
        if (driver == Driver::MAVLINK && tick % 4000 == 1) {
            const uint8_t heartbeat[9] = {0, 0, 0, 0, 2, 3, 0, 4, 3};
            mavlink(0, heartbeat, sizeof(heartbeat));
        }
        if (attitude_hz && tick % (4000 / attitude_hz) == 2) send_attitude();
        if (autopilot && tick % (4000 / send_hz) == 3) autopilot(*this);
        input.time_us = now_us;
        input.imu = plant.imu();
        input.imu_valid = true;
        input.encoder = plant.encoder();
        input.calibrated_axes = ALL_AXES;
        input.aircraft = P::aircraft_attitude(link.attitude());
        if (tamper) tamper(*this);
        P::Motion_Command request;
        Command command{};
        if (link.take_disarm()) pointing.disarm();
        const bool any = !quiet && tick % 4 == 2 && link.take_command(now_us, request);
        if (any) command = P::controller_command(request);
        if (has_direct) command = direct;
        pointing.step(input, any || has_direct ? &command : nullptr, output);
        has_direct = false;
        if (output.command_result != Command_Result::NONE && command.mode != Mode::KEEP_ALIVE) {
            last = output.command_result;
            refused += last != Command_Result::ACCEPTED;
        }
        if (tick % 4 == 2) {
            status = reporter.report(now_us, Sample{}, any ? &command : nullptr, output, P::Mounting::UNKNOWN);
            P::add_pointing(pointing.status(), now_us, status);
            link.update(now_us, status);
            uint8_t sent[256];
            while (link.pull_external(sent, sizeof(sent), now_us)) {}
            while (link.pull_camera(sent, sizeof(sent), now_us)) {}
            const View v = camera();
            peak_speed = std::max({peak_speed, angle_deg(v.forward, previous.forward) * 1000, angle_deg(v.right, previous.right) * 1000});
            previous = v;
        }
    }
    void run(double seconds, const std::function<void()> &each = nullptr)
    {
        for (long n = std::lround(seconds * 4000); n > 0; n--) {
            step();
            if (each) each();
        }
    }
    // One message from now on, straight to Pointing. Returns what became of it.
    Command_Result send(const Command &command)
    {
        direct = command;
        has_direct = true;
        Command_Result seen = Command_Result::NONE;
        run(0.001, [&] { if (output.command_result != Command_Result::NONE) seen = output.command_result; });
        return seen;
    }
    Command message(Source source, Mode mode, uint8_t earth, double pitch = 0, double yaw = 0, uint32_t lifetime_us = 1000000) const
    {
        Command c{};
        c.receipt_us = now_us;
        c.expiry_us = now_us + lifetime_us;
        c.source = source;
        c.mode = mode;
        c.axes = ALL_AXES;
        c.earth_axes = earth;
        (mode == Mode::RATE ? c.rate_rads : c.angle_rad)[PITCH] = static_cast<float>(pitch);
        (mode == Mode::RATE ? c.rate_rads : c.angle_rad)[YAW] = static_cast<float>(yaw);
        return c;
    }
    bool driven() const
    {
        bool any = output.enabled_axes != 0;
        for (const Axis_Output &axis : output.axis) any = any || axis.kind != Drive_Kind::NONE || axis.voltage_v != 0;
        return any;
    }
    // Arm and wait until targets are accepted.
    void start()
    {
        run(0.01);
        yes("armed", pointing.arm(Source::VEHICLE));
        for (int i = 0; i < 20000 && !(pointing.status().aligned && pointing.status().state == Stabiliser_State::STABILISE); i++) step();
        yes("aligned", pointing.status().aligned);
        run(2.2);
        last = Command_Result::NONE;
        refused = 0;
    }
    void healthy()
    {
        between("controller faults", output.fault_bits, 0, 0);
        between("sensor faults", pointing.status().sensor_faults, 0, 0);
        yes("still active", output.state == State::ACTIVE);
    }
};

const char *side(bool inverted) { return inverted ? " inverted" : " upright"; }
const char *name(Driver d) { return d == Driver::SIYI ? "SIYI driver" : "MAVLink driver"; }

Sim::Base_Motion swing(int axis, double t)
{
    Sim::Base_Motion m;
    m.angle_rad = {0, 0, -0.4};
    if (axis < 3) {
        m.angle_rad[axis] += 5 * DEG * sin(2 * M_PI * 0.5 * t);
    } else {
        for (int i = 0; i < 3; i++) m.angle_rad[i] += 5 * DEG * sin(2 * M_PI * 0.5 * t + i);
    }
    return m;
}

// RI-02: 2 s to settle, then 20 s. RMS at most 1 degree and peak at most 3.
struct Error {
    double squares = 0, peak = 0;
    long n = 0;
    void add(double deg) { squares += deg * deg, peak = std::max(peak, fabs(deg)), n++; }
    double rms() const { return sqrt(squares / static_cast<double>(n)); }
};

void hold_one(Driver driver, bool inverted, int axis, bool lock, bool removed, double pitch)
{
    static const char *const moved[] = {"roll", "pitch", "yaw", "all axes"};
    test = std::string("RI-02 ") + name(driver) + side(inverted) + (lock ? " lock, base " : " follow, base ") + moved[axis] + (removed ? ", stabilisation removed" : "");
    Flight f(driver, inverted, [axis](double t) { return swing(axis, t); });
    f.start();
    // 25 degrees to the right of the vehicle's mean heading of 0.4 rad.
    f.autopilot = [=](Flight &x) { x.angles(pitch, lock ? 0.4 + 25 * DEG : 25 * DEG, lock); };
    f.run(4.0);
    if (!removed) result("target", f.last, Command_Result::ACCEPTED);
    if (removed) {
        pitch = 0;  // the joints hold zero, which is where the error is measured from
        f.removed = true;
        f.autopilot = nullptr;
    }
    f.run(2.0);
    double found_heading = 9;
    Error axis_error, roll_error;
    if (driver == Driver::SIYI && !removed) {
        // This driver closes its own loop with rates, and stops turning the camera inside the
        // dead band of SIYI's rate curve. Judge that offset apart from the stabilisation.
        V3 sum{};
        double yaw_sum = 0;
        f.run(2.0, [&] {
            const View v = f.camera();
            for (int i = 0; i < 3; i++) sum[i] += v.forward[i];
            yaw_sum += 1;
        });
        for (double &s : sum) s /= yaw_sum;
        below("standing offset left by the driver, deg", fabs(asin(-sum[2]) - pitch) / DEG, 6.0);
        pitch = asin(-sum[2]);
        if (lock) found_heading = atan2(sum[1], sum[0]);
    }
    double heading = lock ? 0.4 + (removed ? 0 : 25 * DEG) : 0;
    if (found_heading < 9) heading = found_heading;
    f.run(20.0, [&] {
        if (f.tick % 40) return;
        const View v = f.camera();
        // In follow mode only the elevation is fixed to the earth.
        const double yaw = lock ? heading : atan2(v.forward[1], v.forward[0]);
        axis_error.add(angle_deg(v.forward, wanted(0, pitch, yaw).forward));
        roll_error.add(asin(std::clamp(v.right[2], -1.0, 1.0)) / DEG);
    });
    if (removed) {
        const bool tilts = axis == 0;
        between("this check would fail: RMS, deg", tilts ? roll_error.rms() : axis_error.rms(), 1.5, 90);
        between("this check would fail: peak, deg", tilts ? roll_error.peak : axis_error.peak, 3.5, 90);
        return;
    }
    below("optical axis RMS, deg", axis_error.rms(), 1.0);
    below("optical axis peak, deg", axis_error.peak, 3.0);
    below("horizon roll RMS, deg", roll_error.rms(), 1.0);
    below("horizon roll peak, deg", roll_error.peak, 3.0);
    if (!lock) between("yaw joint stays near 25 deg right", (inverted ? 1 : -1) * f.joint_deg(YAW), 15, 35);
    f.healthy();
}

void hold(Driver driver, bool inverted)
{
    for (int axis = 0; axis < 4; axis++) {
        hold_one(driver, inverted, axis, true, false, -20 * DEG);
        hold_one(driver, inverted, axis, false, false, inverted ? 30 * DEG : -45 * DEG);
        if (axis < 3) hold_one(driver, inverted, axis, true, true, 0);
    }
}

// Absolute directions: signs, frames and the mix of earth and vehicle axes.
void directions()
{
    for (bool inverted : {false, true}) {
        const auto tilted = [](double) { Sim::Base_Motion m; m.angle_rad = {8 * DEG, -6 * DEG, -50 * DEG}; return m; };
        const double down = inverted ? 20 * DEG : -90 * DEG;  // an inverted gimbal looks up instead
        const struct { const char *name; double roll, pitch, yaw; bool lock; } cases[] = {
            {"level, north-east", 0, 0, 45 * DEG, true},       {"down 30, east", 0, -20 * DEG, 90 * DEG, true},
            {"end of pitch travel", 0, inverted ? down : -80 * DEG, 10 * DEG, true}, {"rolled 10", 10 * DEG, -15 * DEG, 30 * DEG, true},
            {"nose", 0, 0, 0, false},                          {"right 40 down 20", 0, -20 * DEG, 40 * DEG, false},
            {"left 60 up 10", 0, 10 * DEG, -60 * DEG, false},
        };
        for (const auto &c : cases) {
            test = std::string("MAVLink angles") + side(inverted) + ", " + c.name;
            Flight f(Driver::MAVLINK, inverted, tilted);
            f.start();
            f.autopilot = [&c](Flight &x) { x.mavlink_angles(c.roll, c.pitch, c.yaw, c.lock); };
            f.run(5.0);
            result("accepted", f.last, Command_Result::ACCEPTED);
            between("none refused", f.refused, 0, 0);
            const View v = f.camera();
            if (c.lock) {
                const View w = wanted(c.roll, c.pitch, c.yaw);
                below("optical axis error, deg", angle_deg(v.forward, w.forward), 0.7);
                below("horizon error, deg", angle_deg(v.right, w.right), 0.7);
                yes("heading held to the compass", f.pointing.status().heading_held);
            } else {
                between("elevation, deg", -asin(v.forward[2]) / DEG, c.pitch / DEG - 0.5, c.pitch / DEG + 0.5);
                between("horizon roll, deg", asin(v.right[2]) / DEG, -0.5, 0.5);
                between("yaw joint, deg right", (inverted ? 1 : -1) * f.joint_deg(YAW), c.yaw / DEG - 1, c.yaw / DEG + 1);
            }
            yes("mode reported", (f.pointing.status().yaw_mode == Yaw_Mode::LOCK) == c.lock);
            f.healthy();
        }
        for (Driver driver : {Driver::MAVLINK, Driver::SIYI}) {
            test = std::string(name(driver)) + side(inverted) + " rates, lock then follow";
            const auto turning = [](double t) { Sim::Base_Motion m; m.angle_rad = {0, 0, -5 * DEG * std::max(t - 4.0, 0.0)}; return m; };
            Flight f(driver, inverted, turning);
            f.start();
            bool lock = true;
            double pitch_rate = -10 * DEG, yaw_rate = 20 * DEG;
            f.autopilot = [&](Flight &x) {
                if (driver == Driver::SIYI) x.siyi_rotate(100 * pitch_rate / (90 * DEG), 100 * yaw_rate / (90 * DEG), lock);
                else x.mavlink_rates(0, pitch_rate, yaw_rate, lock);
            };
            const View before = f.camera();
            f.run(1.0);
            pitch_rate = yaw_rate = 0;
            f.run(1.0);
            const View after = f.camera();
            result("accepted", f.last, Command_Result::ACCEPTED);
            const double turned = std::remainder(atan2(after.forward[1], after.forward[0]) - atan2(before.forward[1], before.forward[0]), 2 * M_PI) / DEG;
            // The SIYI rate curve is not linear, so only its direction is judged here.
            between("yaw turned right over the ground, deg", turned, driver == Driver::SIYI ? 1 : 16, 21);
            between("pitch went down, deg", -asin(after.forward[2]) / DEG, -11, driver == Driver::SIYI ? -0.5 : -8);
            f.run(5.0);
            below("lock: heading kept while the vehicle turns, deg", angle_deg(f.camera().forward, after.forward), 1.0);
            lock = false;
            f.run(4.0);
            const double lag = (inverted ? 1 : -1) * f.joint_deg(YAW);
            f.run(3.0);
            between("follow: camera turns with the vehicle, deg", (inverted ? 1 : -1) * f.joint_deg(YAW) - lag, -2, 2);
            below("follow: elevation kept, deg", fabs(-asin(f.camera().forward[2]) + asin(after.forward[2])) / DEG, 0.3);
            f.healthy();
        }
    }
}

void refusals()
{
    test = "not yet aligned";
    {
        Flight f(Driver::MAVLINK, false);
        f.run(0.1);
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.5, 0.3, false); };
        f.run(0.2);
        result("before arming", f.last, Command_Result::NOT_ACTIVE);
        f.pointing.arm(Source::VEHICLE);
        bool moved = false;
        f.run(0.4, [&] { moved = moved || fabs(f.joint_deg(PITCH)) > 1.0; });
        result("while centring", f.last, Command_Result::NO_ATTITUDE);
        yes("joints held meanwhile", !moved);
        f.run(3.0);
        result("accepted once aligned", f.last, Command_Result::ACCEPTED);
        between("then the repeated target is flown, deg", -asin(f.camera().forward[2]) / DEG, -0.5 / DEG - 0.5, -0.5 / DEG + 0.5);
    }
    test = "no vehicle heading";
    for (unsigned hz : {0U, 10U}) {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = hz;
        f.start();
        const View before = f.camera();
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.5, 1.0, true); };
        f.run(1.0);
        result("fixed heading refused", f.last, Command_Result::NO_HEADING);
        below("camera did not move, deg", angle_deg(f.camera().forward, before.forward), 0.5);
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.5, 0.5, false); };
        f.run(3.0);
        result("horizon and vehicle yaw need none", f.last, Command_Result::ACCEPTED);
        between("joint yaw, deg right", -f.joint_deg(YAW), 0.5 / DEG - 1, 0.5 / DEG + 1);
        f.healthy();
    }
    test = "joint target for a horizon axis";
    {
        Flight f(Driver::MAVLINK, false);
        f.start();
        for (uint8_t earth : {0, 1, 2, 4}) {
            Command c{};
            c.receipt_us = f.now_us;
            c.expiry_us = f.now_us + 100000;
            c.source = Source::VEHICLE;
            c.mode = Mode::ANGLE;
            c.axes = ALL_AXES;
            c.earth_axes = earth;
            c.angle_rad[PITCH] = -0.5f;
            Command_Result seen = Command_Result::NONE;
            for (int i = 0; i < 8; i++) {
                f.input.time_us = f.now_us + 250 * (static_cast<uint64_t>(i) + 1);
                f.pointing.step(f.input, i == 0 ? &c : nullptr, f.output);
                if (f.output.command_result != Command_Result::NONE) seen = f.output.command_result;
            }
            f.tick += 8;
            f.now_us += 2000;
            result("refused, not reinterpreted", seen, Command_Result::BAD_FRAME);
        }
    }
    test = "contradictory yaw frame flags";
    {
        Flight f(Driver::MAVLINK, false);
        f.start();
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.5, 0.5, false, 32 | 64); };
        f.run(1.0);
        yes("never reaches the controller", f.last == Command_Result::NONE && fabs(f.joint_deg(PITCH)) < 1);
        // The explicit form of the usual case: roll and pitch locked, yaw in the vehicle frame.
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.5, 0.5, false, 4 | 8 | 32); };
        f.run(3.0);
        result("roll and pitch lock with vehicle yaw", f.last, Command_Result::ACCEPTED);
        between("joint yaw, deg right", -f.joint_deg(YAW), 0.5 / DEG - 1, 0.5 / DEG + 1);
    }
}

void losses()
{
    for (bool inverted : {false, true}) {
        const auto turning = [](double t) { Sim::Base_Motion m; m.angle_rad = {3 * DEG * sin(2 * t), 0, 20 * DEG * sin(0.5 * t)}; return m; };
        test = std::string("vehicle heading goes stale") + side(inverted);
        Flight f(Driver::MAVLINK, inverted, turning);
        f.start();
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.3, 0.2, true); };
        f.run(5.0);
        yes("held to the compass", f.pointing.status().heading_held);
        const View before = f.camera();
        f.attitude_hz = 0;
        f.peak_speed = 0;
        f.run(1.0);
        yes("loss reported", !f.pointing.status().heading_held && !f.pointing.status().heading_valid);
        result("repeated heading now refused", f.last, Command_Result::NO_HEADING);
        f.run(60.0);
        const double drift = angle_deg(f.camera().forward, before.forward);
        // The synthetic gyro is biased by up to 0.1 deg/s, so 60 s may cost about 6 degrees.
        below("heading kept on the gyro, drift in 60 s, deg", drift, 7.0);
        below("no jump, deg/s", f.peak_speed, 20);
        f.attitude_hz = 50;
        f.run(6.0);
        result("accepted again", f.last, Command_Result::ACCEPTED);
        below("back on the heading, deg", angle_deg(f.camera().forward, wanted(0, -0.3, 0.2).forward), 0.7);
        below("slewed back, deg/s", f.peak_speed, 90);
        f.healthy();

        test = std::string("attitude lost in flight") + side(inverted);
        const double joint[2] = {f.joint_deg(PITCH), f.joint_deg(YAW)};
        f.base = [hold = f.pose(f.time_s()), inverted](double) { Sim::Base_Motion m = hold; if (inverted) m.angle_rad[ROLL] -= M_PI; return m; };
        f.tamper = [](Flight &x) { x.input.imu.gyro[1] = static_cast<int16_t>(32700 + (x.tick & 31)); };
        f.run(0.02);
        f.last = Command_Result::NONE;
        yes("no longer aligned", !f.pointing.status().aligned);
        double moved = 0;
        f.run(0.15, [&] { moved = std::max({moved, fabs(f.joint_deg(PITCH) - joint[0]), fabs(f.joint_deg(YAW) - joint[1])}); });
        below("joints held where they were, deg", moved, 2.0);
        result("target refused", f.last, Command_Result::NO_ATTITUDE);
        // Short knocks keep it from converging again, without ever being a sensor fault.
        f.tamper = [](Flight &x) { if (x.tick % 400 < 30) x.input.imu.gyro[1] = static_cast<int16_t>(32700 + (x.tick & 31)); };
        f.run(1.5, [&] { moved = std::max({moved, fabs(f.joint_deg(PITCH) - joint[0]), fabs(f.joint_deg(YAW) - joint[1])}); });
        yes("still not aligned", !f.pointing.status().aligned);
        below("and still held there, deg", moved, 3.0);
        f.tamper = nullptr;
        f.run(8.0);
        result("accepted after realigning", f.last, Command_Result::ACCEPTED);
        below("back on target, deg", angle_deg(f.camera().forward, wanted(0, -0.3, 0.2).forward), 0.7);
        f.healthy();
    }
}

void reach()
{
    for (bool inverted : {false, true}) {
        const double flip = inverted ? -1 : 1;
        test = std::string("horizon target beyond the pitch limit") + side(inverted);
        // The vehicle pitches 30 degrees away from the target's side in 1 s, stays and returns.
        const auto pitching = [](double t) {
            Sim::Base_Motion m;
            const double s = std::clamp(t - 8.0, 0.0, 1.0) - std::clamp(t - 14.0, 0.0, 1.0);
            m.angle_rad[PITCH] = -30 * DEG * (1 - cos(M_PI * s)) / 2;
            return m;
        };
        Flight f(Driver::MAVLINK, inverted, pitching);
        f.start();
        f.autopilot = [flip](Flight &x) { x.mavlink_angles(0, flip * 15 * DEG, 0, true); };
        while (f.time_s() < 7.9) f.step();
        between("on target first, deg", -flip * asin(f.camera().forward[2]) / DEG, 14.5, 15.5);
        double furthest = 0, overshoot = 0;
        bool limited = false;
        f.peak_speed = 0;
        while (f.time_s() < 20) {
            f.step();
            furthest = std::max(furthest, f.joint_deg(PITCH));
            limited = limited || (f.pointing.status().limited_axes & axis_bit(PITCH));
            if (f.time_s() > 15.1) overshoot = std::max(overshoot, fabs(-flip * asin(f.camera().forward[2]) / DEG - 15));
        }
        yes("limit reported", limited);
        between("joint stops at its 25 degree limit", furthest, 24, 26);
        below("camera never faster than the vehicle, deg/s", f.peak_speed, 60);
        below("no overshoot after the return, deg", overshoot, 1.0);
        f.healthy();

        test = std::string("heading beyond the yaw limit") + side(inverted);
        const auto yawing = [](double t) {
            Sim::Base_Motion m;
            m.angle_rad[YAW] = 30 * DEG * (std::clamp(t - 8.0, 0.0, 5.5) - std::clamp(t - 18.0, 0.0, 5.5));
            return m;
        };
        Flight g(Driver::MAVLINK, inverted, yawing);
        g.start();
        g.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.2, 0, true); };
        double yaw = 0;
        limited = false;
        g.run(1);
        g.peak_speed = 0;
        while (g.time_s() < 26) {
            g.step();
            yaw = std::max(yaw, fabs(g.joint_deg(YAW)));
            limited = limited || (g.pointing.status().limited_axes & axis_bit(YAW));
        }
        yes("limit reported", limited);
        between("joint stops at its 135 degree limit", yaw, 134, 136);
        below("carried along no faster than the vehicle, deg/s", g.peak_speed, 50);
        below("heading regained, deg", angle_deg(g.camera().forward, wanted(0, -0.2, 0).forward), 0.7);
        g.healthy();

        test = std::string("vehicle turns right round") + side(inverted);
        const auto circle = [](double t) { Sim::Base_Motion m; m.angle_rad[YAW] = -20 * DEG * std::clamp(t - 8.0, 0.0, 18.0); return m; };
        Flight h(Driver::MAVLINK, inverted, circle);
        h.start();
        h.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.2, 0, true); };
        yaw = 0;
        h.run(1);
        h.peak_speed = 0;
        h.run(25, [&] { yaw = std::max(yaw, fabs(h.joint_deg(YAW))); });
        below("joint limit kept, deg", yaw, 136);
        below("unwound at the slew rate, deg/s", h.peak_speed, 110);
        below("heading regained, deg", angle_deg(h.camera().forward, wanted(0, -0.2, 0).forward), 0.7);
        h.healthy();
    }
}

// A refused target shows that its sender is there, and nothing more.
void lease()
{
    constexpr uint8_t LEVEL = 3, HEADING = 7;
    const Source V = Source::VEHICLE, C = Source::CAMERA;
    test = "refused targets keep the joints driven";
    {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.start();
        double moved = 0;
        for (int i = 0; i < 120; i++) {
            if (i % 2 == 0) result("refused", f.send(f.message(V, Mode::ANGLE, HEADING, -0.5, 1)), Command_Result::NO_HEADING);
            f.run(0.1, [&] { moved = std::max(moved, fabs(f.joint_deg(PITCH)) + fabs(f.joint_deg(YAW))); });
        }
        f.healthy();
        below("joints still, deg", moved, 1.0);
        test = "refusals of others do not keep a silent owner's lease";
        result("no control without takeover", f.send(f.message(C, Mode::ANGLE, LEVEL, -0.2, 0)), Command_Result::LEASE_HELD);
        f.quiet = true;
        for (int i = 0; i < 14; i++) {
            f.run(0.4);
            f.send(f.message(C, Mode::ANGLE, HEADING, -0.5, 1));
        }
        yes("lease ended", f.output.state == State::READY && f.output.stop_reason == Stop_Reason::LEASE_EXPIRED);
    }
    test = "a refused takeover changes nothing";
    {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.start();
        f.quiet = true;
        const auto takeover = [&](Source source, Mode mode, uint8_t earth, double yaw) {
            Command c = f.message(source, mode, earth, 0, yaw, 3000000);
            c.takeover = true;
            return f.send(c);
        };
        result("camera moves", takeover(C, Mode::RATE, LEVEL, 0.5), Command_Result::ACCEPTED);
        f.run(0.5);
        between("moving, deg/s", -f.plant.joint_rads()[YAW] / DEG, 15, 40);
        result("refused target", takeover(V, Mode::ANGLE, HEADING, 1), Command_Result::NO_HEADING);
        yes("the camera keeps control", f.output.lease_source == C);
        const double at = f.joint_deg(YAW);
        f.run(0.5);
        between("and goes on moving, deg", fabs(f.joint_deg(YAW) - at), 10, 18);
        result("a takeover that is accepted moves", takeover(V, Mode::ANGLE, LEVEL, 0), Command_Result::ACCEPTED);
        yes("the vehicle has control", f.output.lease_source == V);
        result("the camera is refused", f.send(f.message(C, Mode::RATE, LEVEL, 0, 0.5)), Command_Result::LEASE_HELD);
        f.run(2.0);
        below("there, deg", fabs(f.joint_deg(YAW)), 1.0);
        f.healthy();
    }
    test = "one refused message, repeated";
    {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.start();
        f.quiet = true;
        const Command old = f.message(V, Mode::ANGLE, HEADING, -0.5, 0.5, 5000000);
        result("refused at first", f.send(old), Command_Result::NO_HEADING);
        f.attitude_hz = 50;
        f.run(1.5);
        yes("heading known by now", f.pointing.status().heading_valid);
        result("still refused", f.send(old), Command_Result::REPLAYED);
        f.run(1.0);
        below("nothing moved, deg", fabs(f.joint_deg(PITCH)) + fabs(f.joint_deg(YAW)), 1.0);
        for (int i = 0; i < 40; i++) {
            f.run(0.1);
            f.send(old);
        }
        yes("does not renew the lease", f.output.state == State::READY && f.output.stop_reason == Stop_Reason::LEASE_EXPIRED);
    }
    test = "a refused message that arrives late";
    {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.start();
        f.quiet = true;
        f.send(f.message(V, Mode::KEEP_ALIVE, 0));
        const Command late = f.message(V, Mode::ANGLE, HEADING, -0.5, 0.5, 5000000);
        f.run(3.0);
        result("refused", f.send(late), Command_Result::NO_HEADING);
        f.run(2.2);
        yes("lease counted from its receipt", f.output.state == State::READY && f.output.stop_reason == Stop_Reason::LEASE_EXPIRED);
    }
    test = "refusals during a move";
    {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.start();
        result("move for 0.5 s", f.send(f.message(V, Mode::RATE, LEVEL, 0, 0.5, 500000)), Command_Result::ACCEPTED);
        f.run(0.3);
        between("moving, deg/s", -f.plant.joint_rads()[YAW] / DEG, 15, 40);
        for (int i = 0; i < 9; i++) {
            result("refused", f.send(f.message(V, Mode::ANGLE, HEADING, 0, 1)), Command_Result::NO_HEADING);
            f.run(0.05);
        }
        const double at = f.joint_deg(YAW);
        f.run(1.0);
        below("ended at its own expiry, moved later deg", fabs(f.joint_deg(YAW) - at), 1.0);
        below("not before, turned deg", fabs(-at - 13), 4.0);
    }
    test = "a stop, then anything in the same millisecond";
    for (int kind = 0; kind < 3; kind++) {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.start();
        result("moving", f.send(f.message(V, Mode::RATE, LEVEL, 0, 0.5, 900000)), Command_Result::ACCEPTED);
        f.run(0.3);
        while (f.tick % 4 != 2) f.step();
        f.direct = f.message(V, Mode::HOLD, 0);
        f.has_direct = true;
        f.step();
        f.direct = kind == 0 ? f.message(V, Mode::ANGLE, HEADING, 0, 1) : kind == 1 ? f.message(C, Mode::RATE, LEVEL, 0, 0.5)
                                                                                   : f.message(V, Mode::KEEP_ALIVE, 0);
        f.has_direct = true;
        f.step();
        f.run(0.15);
        const double at = f.joint_deg(YAW);
        f.run(0.4);
        below("stopped, moved later deg", fabs(f.joint_deg(YAW) - at), 1.0);
    }
}

// The profile allows 60 deg/s. The base is still, so that joints and camera turn alike.
void speeds()
{
    for (bool inverted : {false, true}) {
        constexpr double LIMIT = 66;
        const Source V = Source::VEHICLE;
        const auto peak = [&](Flight &f, double seconds) {
            double fastest = 0;
            f.run(seconds, [&] { for (double w : f.plant.joint_rads()) fastest = std::max(fastest, fabs(w) / DEG); });
            return fastest;
        };
        Flight f(Driver::MAVLINK, inverted);
        f.start();
        test = std::string("fastest move") + side(inverted);
        result("angle", f.send(f.message(V, Mode::ANGLE, 3, -1.2, 2.0)), Command_Result::ACCEPTED);
        between("joint speed, deg/s", peak(f, 4), 50, LIMIT);
        f.send(f.message(V, Mode::RATE, 7, 9, -9));
        between("rate above the limit, deg/s", peak(f, 0.9), 50, LIMIT);
        f.send(f.message(V, Mode::HOLD, 0));
        peak(f, 1.0);
        for (float roll : {-9.0f, 9.0f}) {
            Command c = f.message(V, Mode::RATE, 7);
            c.rate_rads[ROLL] = roll;
            f.send(c);
            between("roll rate above the limit, deg/s", peak(f, 0.9), 50, LIMIT);
        }
        test = std::string("joint and earth targets in turn") + side(inverted);
        double fastest = 0;
        for (int i = 0; i < 16; i++) {
            const double way = i % 2 ? 1 : -1;
            const uint8_t earth = i % 4 < 2 ? 3 : 7;
            const Mode mode = i % 8 < 4 ? Mode::ANGLE : i % 3 ? Mode::RATE : Mode::RECENTER;
            f.send(f.message(V, mode, mode == Mode::RECENTER ? 0 : earth, -0.4 + 0.5 * way, 1.5 * way));
            fastest = std::max(fastest, peak(f, 0.2 + 0.1 * (i % 5)));
        }
        between("joint speed, deg/s", fastest, 30, LIMIT);
        f.healthy();

        test = std::string("attitude lost in mid-move") + side(inverted);
        f.send(f.message(V, Mode::ANGLE, 3, 0, -1.5));
        peak(f, 4);
        f.send(f.message(V, Mode::ANGLE, 3, -0.9, 1.5));
        peak(f, 0.7);
        f.tamper = [](Flight &x) { x.input.imu.gyro[1] = static_cast<int16_t>(32700 + (x.tick & 31)); };
        peak(f, 0.03);  // false rates are obeyed for 5 ms, which gives a kick
        fastest = peak(f, 0.07);
        yes("lost", !f.pointing.status().aligned);
        f.tamper = nullptr;
        f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.9, 1.5, false); };
        fastest = std::max(fastest, peak(f, 9));
        between("joint speed until back on target, deg/s", fastest, 40, LIMIT);
        between("yaw, deg right", -(inverted ? -1 : 1) * f.joint_deg(YAW), 1.5 / DEG - 1, 1.5 / DEG + 1);
        f.healthy();

        test = std::string("attitude lost after a single target") + side(inverted);
        f.autopilot = nullptr;
        f.send(f.message(V, Mode::ANGLE, 3, 0, -1.5, 5000000));
        peak(f, 1.0);
        f.tamper = [](Flight &x) { x.input.imu.gyro[1] = static_cast<int16_t>(32700 + (x.tick & 31)); };
        peak(f, 0.05);
        f.tamper = nullptr;
        peak(f, 7.0);
        below("the target is forgotten, yaw deg", fabs(f.joint_deg(YAW)), 1.0);
        f.healthy();

        test = std::string("at the joint limits") + side(inverted);
        fastest = 0;
        for (double yaw : {4.0, -4.0, 4.0}) {
            for (int i = 0; i < 10; i++) {
                f.send(f.message(V, Mode::RATE, yaw > 0 ? 3 : 7, yaw, yaw));
                fastest = std::max(fastest, peak(f, 0.5));
            }
        }
        f.send(f.message(V, Mode::ANGLE, 7, -0.5, 0));
        fastest = std::max(fastest, peak(f, 4));
        between("joint speed, deg/s", fastest, 50, LIMIT);
        f.healthy();
    }
}

// Something else moves or holds a joint while the stabiliser wants it elsewhere.
void forces()
{
    test = "first motion after arming";
    {
        Flight f(Driver::MAVLINK, false);
        f.plant.set_joint({0, -0.6, 0.6});
        const auto hand = [&] {
            const auto torque = [&](size_t a, double to) { return 3 * (to - f.plant.joint_rad()[a]) - 0.01 * f.plant.joint_rads()[a]; };
            f.plant.disturb({0, torque(1, -0.6), torque(2, 0.6)});
        };
        hand();
        f.run(0.01, hand);
        f.pointing.arm(Source::VEHICLE);
        double strongest = 0;
        long limited = 0;
        f.run(1.0, [&] {
            hand();
            for (uint8_t i = 1; i < 3; i++) {
                if (f.output.unproven_axes & axis_bit(i)) limited++, strongest = std::max(strongest, fabs(static_cast<double>(f.output.axis[i].voltage_v)));
            }
        });
        yes("still unproven", limited > 1000);
        between("30% of 5 V until proven", strongest, 1.4, 1.5001);
    }
    for (int axis = 0; axis < 3; axis++) {
        static const char *const names[] = {"roll", "pitch", "yaw"};
        for (int kind = 0; kind < 3; kind++) {
            static const char *const kinds[] = {" pushed", " held", " held on a moving vehicle"};
            test = std::string(names[axis]) + kinds[kind];
            Flight f(Driver::MAVLINK, false, [=](double t) { return kind == 2 ? swing(3, t) : Sim::Base_Motion{}; });
            f.start();
            f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.3, x.base(0).angle_rad[YAW], true); };
            f.run(3.0);
            const double at = f.plant.joint_rad()[static_cast<size_t>(axis)];
            bool reduced = false;
            double strongest = 0;
            long n = 0;
            const auto hand = [&] {
                const size_t a = static_cast<size_t>(axis);
                Sim::Vec torque{};
                if (kind == 0) {
                    torque[a] = 0.011;  // less than the full drive's
                } else {  // firmly, 12 degrees away from where the joint was
                    const double to = at + std::min(1.0, static_cast<double>(n) / 2000) * 12 * DEG;
                    torque[a] = std::clamp(3 * (to - f.plant.joint_rad()[a]) - 0.01 * f.plant.joint_rads()[a], -0.1, 0.1);
                }
                f.plant.disturb(torque);
                reduced = reduced || (f.output.degraded_axes & axis_bit(static_cast<uint8_t>(axis)));
                if (++n > 6000 && !f.output.probing) strongest = std::max(strongest, fabs(static_cast<double>(f.output.axis[axis].voltage_v)));
            };
            f.run(12.0, hand);
            yes("still active", f.output.state == State::ACTIVE);
            between("faults", f.output.fault_bits, 0, 0);
            if (kind) yes("gave way", reduced);
            if (kind) {  // the published setpoint lies on the side the joint is kept from
                const double right = axis == YAW ? -1 : 1;  // the plant counts yaw to the left
                const double now = right * f.plant.joint_rad()[static_cast<size_t>(axis)];
                yes("setpoint on the right side", (static_cast<double>(f.output.setpoint_rad[axis]) - now) * (right * at - now) > 0);
            }
            if (kind) below("reduced demand, V", strongest, 2.01);
            f.plant.disturb({});
            double fastest = 0, overshoot = 0;
            f.run(6.0, [&] { fastest = std::max(fastest, fabs(f.plant.joint_rads()[static_cast<size_t>(axis)]) / DEG); });
            below("comes back, joint speed deg/s", fastest, 100);
            f.run(1.0, [&] { overshoot = std::max(overshoot, angle_deg(f.camera().forward, wanted(0, -0.3, f.base(0).angle_rad[YAW]).forward)); });
            below("on target again, deg", overshoot, 1.0);
            yes("full demand again", f.output.degraded_axes == 0);
            f.healthy();
        }
    }
}

Sim::Base_Motion turns(int kind, double t)
{
    // 90 degree turns at up to 141 deg/s, and banks and dives of 20 degrees at up to 105 deg/s.
    Sim::Base_Motion m;
    const auto wave = [](double x) { return (1 - cos(2 * M_PI * x)) / 2; };
    const double since = t - 7;
    if (since > 0) {
        if (kind == 0) m.angle_rad[YAW] = 90 * DEG * wave(since / 2);
        if (kind == 1) m.angle_rad[PITCH] = 20 * DEG * wave(since / 0.6);
        if (kind == 2) m.angle_rad[ROLL] = 20 * DEG * wave(since / 0.6);
    }
    return m;
}

void wiring()
{
    for (bool inverted : {false, true}) {
        for (int kind = 0; kind < 7; kind++) {
            static const char *const names[] = {"swinging in roll", "swinging in pitch", "swinging in yaw", "swinging in all axes",
                                                "quick turns", "quick dives", "quick banks"};
            test = std::string("no false trip, vehicle ") + names[kind] + side(inverted);
            Flight f(Driver::MAVLINK, inverted, [kind](double t) { return kind < 4 ? swing(kind, t) : turns(kind - 4, t); });
            f.start();
            bool suspected = false;
            for (bool lock : {true, false}) {
                f.autopilot = [lock](Flight &x) { x.mavlink_angles(0, -0.3, 0.1, lock); };
                f.run(10.0, [&] { suspected = suspected || f.output.probing || f.output.degraded_axes; });
            }
            yes("never even suspected", !suspected);
            f.healthy();
        }
    }
    for (int axis = 0; axis < 3; axis++) {
        for (int base = 0; base < 5; base++) {
            for (bool late : {false, true}) {
                static const char *const names[] = {"roll", "pitch", "yaw"};
                static const char *const bases[] = {" on a still vehicle", " swinging in roll", " swinging in pitch", " swinging in yaw", " swinging in all axes"};
                test = std::string("reversed ") + names[axis] + (late ? " in flight," : " from the start,") + bases[base];
                Flight f(Driver::MAVLINK, false, [base](double t) { return base ? swing(base - 1, t) : Sim::Base_Motion{}; });
                const size_t a = static_cast<size_t>(axis);
                if (late) {
                    f.start();
                    f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.3, 0.1, true); };
                    f.run(4.0);
                } else {
                    f.run(0.01);
                    f.pointing.arm(Source::VEHICLE);
                    f.run(0.002);
                }
                f.plant.config().motor_sign[a] = -1;
                const double from = f.plant.joint_rad()[a];
                double travel = 0;
                long ticks = 0;
                f.run(4.0, [&] {
                    if (f.output.state == State::ACTIVE) ticks++, travel = std::max(travel, fabs(f.plant.joint_rad()[a] - from) / DEG);
                });
                yes("caught", (f.output.fault_bits & fault_bit(Fault::OPPOSED)) != 0);
                below("travel under power, deg", travel, 6.0);
                yes("nothing driven afterwards", !f.driven());
            }
        }
    }
}

// Any failure on any axis turns every drive off in the same tick, and for good.
void inhibits()
{
    const struct { const char *name; std::function<void(Flight &)> tamper; uint32_t faults; } FAILURES[] = {
        {"drive failure on roll", [](Flight &x) { x.input.drive_fault_axes = 1; }, fault_bit(Fault::DRIVE)},
        {"drive failure on yaw", [](Flight &x) { x.input.drive_fault_axes = 4; }, fault_bit(Fault::DRIVE)},
        {"calibration lost on pitch", [](Flight &x) { x.input.calibrated_axes = 5; }, fault_bit(Fault::UNCALIBRATED)},
        {"encoder jump", [](Flight &x) { x.input.encoder.count[1] = static_cast<uint16_t>((x.input.encoder.count[1] + 900) % 4096); }, fault_bit(Fault::AXIS_INVALID)},
    };
    for (const auto &failure : FAILURES) {
        for (unsigned phase = 0; phase < 4; phase++) {
            test = std::string(failure.name) + ", tick " + std::to_string(phase) + " of 4";
            Flight f(Driver::MAVLINK, false, [](double t) { return swing(3, t); });
            f.start();
            f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.3, 0.1, false); };
            f.run(1.0);
            while (f.tick % 4 != phase) f.step();
            yes("driven before", f.driven() && f.output.enabled_axes == ALL_AXES);
            f.tamper = failure.tamper;
            const uint64_t at = f.now_us + 250;
            unsigned late = 0;
            const bool jump = failure.faults == fault_bit(Fault::AXIS_INVALID);
            // The jump must show in several samples before it counts. The others act at once.
            for (int i = 0; i < (jump ? 40 : 1); i++) f.step();
            late += f.driven();
            f.tamper = nullptr;
            f.input.drive_fault_axes = 0;
            f.run(1.0, [&] { late += f.driven(); });
            between("ticks driven after the failure", late, 0, 0);
            yes("latched", f.output.state == State::FAULT && f.output.fault_bits == failure.faults);
            between("in the status", f.status.fault_bits, failure.faults, failure.faults);
            between("health failed", f.status.health, 3, 3);
            if (failure.faults == fault_bit(Fault::DRIVE)) yes("time of the failure kept", f.output.drive_fault_time_us == at);
            yes("arming refused", !f.pointing.arm(Source::VEHICLE) || (f.run(0.01), !f.driven()));
            yes("cleared", f.pointing.clear_fault());
            f.run(0.01);
            yes("not driven until armed", !f.driven());
        }
    }
    test = "disarmed";
    for (unsigned phase = 0; phase < 4; phase++) {
        Flight f(Driver::MAVLINK, false);
        f.start();
        while (f.tick % 4 != phase) f.step();
        f.pointing.disarm();
        unsigned late = 0;
        f.run(0.5, [&] { late += f.driven(); });
        between("ticks driven after disarming", late, 0, 0);
    }
    test = "refusals in the status";
    {
        Flight f(Driver::MAVLINK, false);
        f.attitude_hz = 0;
        f.run(0.01);
        f.pointing.arm(Source::VEHICLE);
        f.run(0.05);
        f.send(f.message(Source::VEHICLE, Mode::ANGLE, 3, -0.2));
        f.run(0.1);
        between("no attitude", f.status.refusal, 13, 13);
        f.quiet = true;  // or the next accepted message clears it
        f.run(4.0);
        between("forgotten", f.status.refusal, 0, 0);
        f.quiet = false;
        f.send(f.message(Source::VEHICLE, Mode::ANGLE, 7, -0.2));
        f.run(0.1);
        between("no heading", f.status.refusal, 14, 14);
        f.healthy();
    }
}

const struct { const char *name, *id; void (*run)(); } CASES[] = {
    {"hold-mavlink-upright", "POINT-RI-02", [] { hold(Driver::MAVLINK, false); }},
    {"hold-mavlink-inverted", "POINT-RI-02", [] { hold(Driver::MAVLINK, true); }},
    {"hold-siyi-upright", "POINT-RI-02", [] { hold(Driver::SIYI, false); }},
    {"hold-siyi-inverted", "POINT-RI-02", [] { hold(Driver::SIYI, true); }},
    {"directions", "POINT-FRAME", directions},
    {"refusals", "POINT-REFUSE", refusals},
    {"losses", "POINT-LOSS", losses},
    {"reach", "POINT-LIMIT", reach},
    {"lease", "POINT-LEASE", lease},
    {"speeds", "POINT-SPEED", speeds},
    {"forces", "POINT-FORCE", forces},
    {"wiring", "POINT-WIRING", wiring},
    {"inhibits", "POINT-INHIBIT", inhibits},
};

// The whole chain on random plants: all axes swinging, lock, a 95 degree turn, then follow.
int sweep(uint32_t first, uint32_t count)
{
    int failed = 0;
    for (uint32_t seed = first; seed < first + count; seed++) {
        const bool inverted = seed & 1;
        Flight f(Driver::MAVLINK, inverted, [](double t) { return swing(3, t); }, Test::random_plant(seed));
        f.run(0.01);
        f.pointing.arm(Source::VEHICLE);
        f.run(4.0);
        const bool aligned = f.pointing.status().state == Stabiliser_State::STABILISE;
        double heading = 0.4 + 40 * DEG;
        bool lock = true;
        f.autopilot = [&](Flight &x) { x.mavlink_angles(0, -20 * DEG, lock ? heading : 0.0, lock); };
        Error error, level;
        const auto measure = [&] {
            if (f.tick % 40) return;
            const View v = f.camera();
            error.add(angle_deg(v.forward, wanted(0, -20 * DEG, lock ? heading : atan2(v.forward[1], v.forward[0])).forward));
            level.add(asin(std::clamp(v.right[2], -1.0, 1.0)) / DEG);
        };
        f.run(3.0);
        f.run(4.0, measure);
        heading -= 95 * DEG;
        f.run(3.0);
        f.run(4.0, measure);
        lock = false;
        f.run(3.0);
        f.run(4.0, measure);
        const bool pass = aligned && !f.refused && !f.output.fault_bits && !f.pointing.status().sensor_faults &&
                          f.output.state == State::ACTIVE && error.rms() <= 1 && error.peak <= 3 && level.rms() <= 1 && level.peak <= 3;
        failed += !pass;
        printf("{\"key\":%u,\"pass\":%s,\"aligned\":%d,\"refused\":%u,\"faults\":%u,\"sensor\":%u,\"rms\":%.3f,\"peak\":%.3f,\"roll_peak\":%.3f}\n",
               seed, pass ? "true" : "false", aligned, f.refused, f.output.fault_bits, f.pointing.status().sensor_faults, error.rms(), error.peak, level.peak);
    }
    return failed ? 1 : 0;
}

// The same plants with one motor reversed, from the start or in flight.
int reversed(uint32_t first, uint32_t count)
{
    int failed = 0;
    for (uint32_t seed = first; seed < first + count; seed++) {
        for (uint8_t axis = 0; axis < 3; axis++) {
            for (bool late : {false, true}) {
                Flight f(Driver::MAVLINK, seed & 1, [](double t) { return swing(3, t); }, Test::random_plant(seed));
                f.run(0.01);
                f.pointing.arm(Source::VEHICLE);
                f.autopilot = [](Flight &x) { x.mavlink_angles(0, -0.3, 0.1, true); };
                f.run(late ? 8.0 : 0.002);
                const bool healthy = f.output.state == State::ACTIVE && !f.output.fault_bits;
                f.plant.config().motor_sign[axis] = -1;
                const double from = f.plant.joint_rad()[axis];
                double travel = 0;
                f.run(5.0, [&] { if (f.driven()) travel = std::max(travel, fabs(f.plant.joint_rad()[axis] - from) / DEG); });
                const bool pass = healthy && f.output.state == State::FAULT && !f.driven();
                failed += !pass;
                printf("{\"key\":%u,\"axis\":%u,\"late\":%d,\"pass\":%s,\"faults\":%u,\"sensor\":%u,\"travel\":%.2f}\n", seed, axis, late,
                       pass ? "true" : "false", f.output.fault_bits, f.pointing.status().sensor_faults, travel);
            }
        }
    }
    return failed ? 1 : 0;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "sweep")) {
        return sweep(static_cast<uint32_t>(atoi(argv[2])), static_cast<uint32_t>(atoi(argv[3])));
    }
    if (argc == 4 && !strcmp(argv[1], "reversed")) {
        return reversed(static_cast<uint32_t>(atoi(argv[2])), static_cast<uint32_t>(atoi(argv[3])));
    }
    bool found = false;
    for (const auto &c : CASES) {
        if (argc == 2 && strcmp(argv[1], c.name)) continue;
        found = true;
        id = c.id;
        c.run();
    }
    return !found || failures ? 1 : 0;
}
