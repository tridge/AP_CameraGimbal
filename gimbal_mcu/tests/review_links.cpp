// Review findings for the links. Each case states the wanted behaviour and FAILS while the
// defect is present. Run: gimbal_mcu/tests/run_review_links.sh [case]
#include <stdlib.h>

#include "../../camera_app/include/camera_app/gimbal_mcu_link.h"
#include "../boards/sim_a8/profile.h"
#include "../core/controller.h"
#include "../protocols/adapter.h"
#include "../protocols/core_settings.h"
#include "model_motor.h"
#include "protocol_check.h"

namespace Protocol_Test {
unsigned failures;
unsigned checks;
}
using namespace Protocol_Test;
using Gimbal::Command_Result;

// A whole MCU: real link, settings and controller.
struct Store : Settings_Storage {
    unsigned saves = 0;
    bool broken = false;
    bool save(const Stored_Settings &) override { saves += !broken; return !broken; }
};
struct Mcu {
    Gimbal::Controller controller{};
    Store store{};
    Core_Settings settings{controller, Gimbal::sim_a8_profile, Gimbal::sim_a8_gains, store};
    Link link;
    Reporter reporter{};
    Gimbal::Sample sample{};
    Gimbal::Output output{};
    Mounting mounting = Mounting::UPRIGHT;
    uint64_t now_us = 1000000;
    unsigned accepted = 0, held = 0;
    uint16_t a8_sequence = 1;

    static Config config()
    {
        Config out;
        out.system_id = 1;
        out.siyi_hardware_id = "73";
        out.firmware_version = 0x00010203;
        return out;
    }
    explicit Mcu(const Stored_Settings *stored = nullptr) : link(config(), &settings)
    {
        settings.begin(stored);
        sample.valid_axes = Gimbal::ALL_AXES;
        tick(); tick(); tick();
    }
    void tick()
    {
        now_us += 1000;
        sample.time_us = now_us;
        move_joints(Motor::WORKING, output, sample);
        Motion_Command request;
        Gimbal::Command command{};
        const bool any = link.take_command(now_us, request);
        if (any) command = controller_command(request);
        controller.step(now_us, sample, any ? &command : nullptr, output);
        if (any && command.mode != Gimbal::Mode::KEEP_ALIVE) {
            accepted += output.command_result == Command_Result::ACCEPTED;
            held += output.command_result == Command_Result::LEASE_HELD;
        }
        link.update(now_us, reporter.report(now_us, sample, any ? &command : nullptr, output, mounting, settings.failed()));
    }
    void run(uint32_t ms) { while (ms--) tick(); }
    void arm(Gimbal::Source source) { CHECK(controller.arm(source)); tick(); CHECK(output.state == Gimbal::State::ACTIVE); }
    void a8(uint8_t flags, uint8_t command, const uint8_t *data, size_t size)
    {
        uint8_t f[A8_FRAME_MAX];
        const size_t n = build_a8(f, sizeof(f), flags, a8_sequence++, command, data, size);
        f[7] = 0x2C; f[8] = 0x2E;
        put_u16(f + n - 2, crc16_xmodem(f, n - 2));
        for (size_t i = 0; i < n; i++) link.receive_camera(f[i], now_us);
    }
    void sdk(uint8_t opcode, const uint8_t *data, size_t size, uint8_t control = 1, uint16_t sequence = 1)
    {
        uint8_t f[SIYI_FRAME_MAX];
        const size_t n = build_siyi(f, sizeof(f), control, sequence, opcode, data, size);
        for (size_t i = 0; i < n; i++) link.receive_external(f[i], now_us);
    }
    void rate(int yaw, int pitch)
    {
        const uint8_t p[2] = {uint8_t(yaw), uint8_t(pitch)};
        sdk(7, p, 2);
    }
    // First SDK reply with this opcode, as ArduPilot would parse it.
    bool reply(uint8_t opcode, uint8_t *out, size_t &size)
    {
        static uint8_t all[8192];
        size_t n = 0;
        for (int i = 0; i < 60; i++) { tick(); n += link.pull_external(all + n, sizeof(all) - n, now_us); }
        for (size_t at = 0; at < n; at++) {
            const Scan s = scan_siyi(all + at, n - at);
            if (s.result == Scan::Result::COMPLETE && all[at + 7] == opcode) {
                size = s.size - SIYI_OVERHEAD;
                memcpy(out, all + at + 8, size);
                return true;
            }
        }
        return false;
    }
    void write(uint32_t request, const char *name, float value)
    {
        uint8_t p[APCAM_GMCU_WRITE_SIZE]{};
        put_u32(p, request);
        strncpy(reinterpret_cast<char *>(p) + 4, name, 16);
        put_float(p + 20, value);
        a8(0x09, APCAM_GMCU_PARAM_WRITE, p, sizeof(p));
    }
    bool write_reply(uint8_t *out)
    {
        static uint8_t all[16384];
        size_t n = 0;
        bool found = false;
        for (int i = 0; i < 60; i++) { tick(); n += link.pull_camera(all + n, sizeof(all) - n, now_us); }
        for (size_t at = 0; at < n; at++) {
            const Scan s = scan_a8(all + at, n - at);
            if (s.result == Scan::Result::COMPLETE && all[at + 10] == APCAM_GMCU_PARAM_WRITE) {
                memcpy(out, all + at + 11, APCAM_GMCU_WRITE_REPLY_SIZE);
                found = true;
            }
        }
        return found;
    }
    void mavlink(uint8_t system, uint8_t component, uint32_t id, const uint8_t *data, size_t size)
    {
        uint8_t f[300];
        const size_t n = build_mavlink2(f, sizeof(f), 0, system, component, id, data, size);
        for (size_t i = 0; i < n; i++) link.receive_external(f[i], now_us);
    }
    void set_attitude(uint8_t system, uint16_t flags, const float *q, float roll, float pitch, float yaw)
    {
        uint8_t p[32]{};
        for (int i = 0; i < 4; i++) put_float(p + 4 * i, q ? q[i] : NAN);
        put_float(p + 16, roll); put_float(p + 20, pitch); put_float(p + 24, yaw);
        put_u16(p + 28, flags); p[30] = 1; p[31] = 154;
        mavlink(system, 1, 284, p, 32);
    }
};

// The camera only polls (6B/0D, 17) and answers the vehicle. The pilot must get control back.
static void camera_lockout()
{
    Mcu m;
    m.arm(Gimbal::Source::CAMERA);
    const uint8_t hz = 10;
    for (int s = 0; s < 600; s++) {
        m.a8(0x09, 0x0D, &hz, 1);
        m.rate(50, 0);
        m.run(100);
    }
    CHECK(m.accepted > 0);  // one minute of pilot requests, none accepted
    printf("  vehicle: %u accepted, %u LEASE_HELD in 60 s, camera sent no motion\n", m.accepted, m.held);
}

// ArduPilot polls 0D at 20 Hz for ever, so the web operator cannot ever take over either.
static void vehicle_lockout()
{
    Mcu m;
    m.arm(Gimbal::Source::VEHICLE);
    for (int s = 0; s < 1200; s++) {
        m.sdk(0x0D, nullptr, 0);
        const uint8_t p[2] = {50, 0};
        m.a8(0x08, 0x06, p, 2);
        m.run(50);
    }
    CHECK(m.accepted > 0);
    printf("  camera: %u accepted, %u LEASE_HELD in 60 s, vehicle sent no motion\n", m.accepted, m.held);
}

// Our own replies echoed by the port must not show that a vehicle is present.
static void echo_keeps_lease()
{
    Mcu m;
    m.arm(Gimbal::Source::VEHICLE);
    for (int s = 0; s < 100; s++) {
        const uint8_t pose[12]{};
        m.sdk(0x0D, pose, 12, 2);
        m.run(100);
    }
    CHECK(m.output.state != Gimbal::State::ACTIVE);
}

// AP_Mount_Siyi::process_packet ignores versions whose camera part is zero, so healthy() and
// the arming check never pass.
static void ardupilot_version()
{
    Mcu m;
    uint8_t v[64]; size_t n = 0;
    m.sdk(0x01, nullptr, 0);
    const bool got = m.reply(0x01, v, n);
    CHECK(got && (n == 8 || n == 12));
    CHECK(got && (v[0] || v[1] || v[2]));
}

// AP_Mount_Siyi::set_motion_mode: the answer must become the requested mode, or ArduPilot
// repeats 0C and 0A for each 50 Hz target.
static void ardupilot_mode()
{
    Mcu m;
    const uint8_t follow = 4;
    m.sdk(0x0C, &follow, 1);
    uint8_t v[64]; size_t n = 0;
    CHECK(m.reply(0x19, v, n) && n == 1);
    CHECK(n == 1 && v[0] == 1);
}

// The loop of AP_Mount_Siyi::send_target_angles through the real decoder and motor model.
static void ardupilot_angles()
{
    for (int mounting = 1; mounting <= 2; mounting++)
    for (int sign = -1; sign <= 1; sign += 2) {
        Mcu m;
        m.mounting = static_cast<Mounting>(mounting);
        m.arm(Gimbal::Source::VEHICLE);
        const double want_pitch = sign > 0 ? 15 : -45, want_yaw = sign * 60;
        double pitch = 0, yaw = 0;
        for (int i = 0; i < 300; i++) {
            uint8_t v[64]; size_t n = 0;
            m.sdk(0x0D, nullptr, 0);
            if (!m.reply(0x0D, v, n)) { CHECK(!"pose reply"); break; }
            yaw = -get_i16(v) * 0.1;
            pitch = get_i16(v + 2) * 0.1;
            if (mounting == 2) { pitch = -remainder(pitch + 180, 360); yaw = -yaw; }
            const auto scalar = [](double e) { return int(fmax(-100, fmin(100, 100 * e * 1.5 / 90))); };
            m.rate(scalar(want_yaw - yaw), scalar(want_pitch - pitch));
        }
        printf("  mounting %d want pitch %.0f yaw %.0f: AP sees %.1f %.1f, joints %.1f %.1f\n", mounting, want_pitch,
               want_yaw, pitch, yaw, m.sample.angle_rad[1] * 180 / M_PI, m.sample.angle_rad[2] * 180 / M_PI);
        CHECK(fabs(pitch - want_pitch) < 4 && fabs(yaw - want_yaw) < 4);
        CHECK(fabs(m.sample.angle_rad[2] * 180 / M_PI - want_yaw) < 4);
        CHECK(fabs(m.sample.angle_rad[1] * 180 / M_PI - want_pitch) < 4);
    }
}

// AP_Mount_MAVLink: angles, rates at the default 10 Hz, stop, and retract.
static void ardupilot_mavlink()
{
    Mcu m;
    m.arm(Gimbal::Source::VEHICLE);
    const double p = -45 * M_PI / 360, y = 60 * M_PI / 360;
    const float q[4] = {float(cos(p) * cos(y)), float(-sin(p) * sin(y)), float(sin(p) * cos(y)), float(cos(p) * sin(y))};
    for (int i = 0; i < 60; i++) { m.set_attitude(1, 0, q, NAN, NAN, NAN); m.run(100); }
    CHECK(fabs(m.sample.angle_rad[1] + M_PI / 4) < 0.02 && fabs(m.sample.angle_rad[2] - M_PI / 3) < 0.02);
    for (int i = 0; i < 10; i++) { m.set_attitude(1, 0, nullptr, 0, 0.1f, -0.2f); m.run(100); }
    CHECK(m.output.setpoint_rads[1] > 0.05f && m.output.setpoint_rads[2] < -0.1f);
    m.set_attitude(1, 0, nullptr, 0, 0, 0); m.run(1000);
    CHECK(fabsf(m.output.setpoint_rads[2]) < 1e-3f);
    // Earth-frame yaw, which ArduPilot uses for pilot "lock" and ROI
    const unsigned before = m.accepted;
    for (int i = 0; i < 10; i++) { m.set_attitude(1, 4 | 8 | 16, nullptr, 0, 0.1f, 0); m.run(100); }
    printf("  %u of 10 earth-frame rates accepted (gimbal-mcu-stab covers this)\n", m.accepted - before);
}

// The gimbal manager is the autopilot. Another system on the same bus must not steer.
static void second_mavlink_sender()
{
    Mcu m;
    m.arm(Gimbal::Source::VEHICLE);
    m.set_attitude(1, 0, nullptr, 0, 0, 0);
    m.tick();
    const unsigned before = m.accepted;
    m.set_attitude(255, 0, nullptr, 0, 0.3f, 0.3f);
    m.tick();
    CHECK(m.accepted == before);
}

// ArduPilot forwards heartbeats of other vehicles to this port. If one comes first, the
// gimbal adopts that system and never returns while both keep sending.
static void other_vehicle_first()
{
    Config config;
    config.system_id = 0;
    Link link(config);
    Status status{};
    uint64_t now_us = 1000000;
    unsigned mine = 0;
    const auto send = [&](uint8_t system, uint32_t id, const uint8_t *p, size_t n) {
        uint8_t f[300];
        const size_t size = build_mavlink2(f, sizeof(f), 0, system, 1, id, p, n);
        for (size_t i = 0; i < size; i++) link.receive_external(f[i], now_us);
    };
    const uint8_t beat[9] = {0, 0, 0, 0, 2, 3, 81, 4, 3};
    uint8_t set[32]{};
    for (int i = 0; i < 4; i++) put_float(set + 4 * i, NAN);
    put_float(set + 20, 0.1f);
    set[30] = 1; set[31] = 154;
    for (int second = 0; second < 120; second++) {
        send(2, 0, beat, 9);
        now_us += 500000;
        send(1, 0, beat, 9);
        send(1, 284, set, 32);
        Motion_Command c;
        while (link.take_command(now_us, c)) mine += c.motion == Motion::RATE;
        now_us += 500000;
        link.update(now_us, status);
    }
    printf("  %u of 120 requests from our own autopilot were understood\n", mine);
    CHECK(mine > 0);
}

// An unknown MAVLink message is searched for SDK packets inside it.
static void sdk_inside_unknown_mavlink()
{
    Mcu m;
    m.arm(Gimbal::Source::VEHICLE);
    uint8_t f[64] = {0xFD, 20, 0, 0, 1, 1, 1, 0x39, 0x30, 0};  // message 12345
    const uint8_t centre = 1;
    build_siyi(f + 10, 40, 1, 9, 0x08, &centre, 1);
    for (int i = 0; i < 32; i++) m.link.receive_external(f[i], m.now_us);
    m.run(100);
    CHECK(m.accepted == 0);
}

// Roll is the middle joint (yaw, roll, pitch: AP_Mount_Siyi uses from_vector312).
static void attitude_order()
{
    Status s{};
    s.angle_rad[0] = 0.2f; s.angle_rad[1] = -1.2f; s.angle_rad[2] = 0.5f;
    uint8_t out[ATTITUDE_STATUS_SIZE];
    encode_attitude_status(out, s, 0);
    double q[4];
    for (int i = 0; i < 4; i++) q[i] = get_float(out + 4 + 4 * i);
    const double cr = cos(.1), sr = sin(.1), cp = cos(-.6), sp = sin(-.6), cy = cos(.25), sy = sin(.25);
    // qz * qx * qy
    const double w[4] = {cy * cr * cp - sy * sr * sp, cy * sr * cp - sy * cr * sp, cy * cr * sp + sy * sr * cp, sy * cr * cp + cy * sr * sp};
    double dot = 0;
    for (int i = 0; i < 4; i++) dot += q[i] * w[i];
    const double error = 2 * acos(fmin(1, fabs(dot))) * 180 / M_PI;
    printf("  reported attitude is %.1f deg from the joints' true attitude\n", error);
    CHECK(error < 0.5);
}

// A copy of a motion frame inside one second must never run again, whatever came between.
static void replay_after_eight()
{
    Mcu m;
    m.arm(Gimbal::Source::CAMERA);
    const uint8_t right[2] = {80, 0};
    m.a8(0x08, 0x06, right, 2);
    m.tick();
    for (uint8_t i = 0; i < 8; i++) { const uint8_t p[2] = {uint8_t(10 + i), 0}; m.a8(0x08, 0x06, p, 2); m.run(50); }
    const uint8_t stop[2] = {0, 0};
    m.a8(0x08, 0x06, stop, 2);
    m.run(100);
    const unsigned before = m.accepted;
    m.a8_sequence = 1;
    m.a8(0x08, 0x06, right, 2);
    m.run(5);
    CHECK(m.accepted == before);
}

// A delayed older motion frame that arrives after a stop must not restart the gimbal.
static void reorder_after_stop()
{
    Mcu m;
    m.arm(Gimbal::Source::CAMERA);
    const uint8_t right[2] = {80, 0}, stop[2] = {0, 0};
    m.a8_sequence = 11;
    m.a8(0x08, 0x06, stop, 2);
    m.tick();
    const unsigned before = m.accepted;
    m.a8_sequence = 10;
    m.a8(0x08, 0x06, right, 2);
    m.tick();
    CHECK(m.accepted == before);
}

// A new request that reuses the last number, as after a camera restart, is another request.
static void write_number_reuse()
{
    Mcu m;
    uint8_t r[APCAM_GMCU_WRITE_REPLY_SIZE];
    m.write(1, "yaw_rate_max", 20);
    CHECK(m.write_reply(r) && r[20] == APCAM_GMCU_STORED);
    m.write(1, "pitch_rate_max", 30);
    CHECK(m.write_reply(r) && memcmp(r + 4, "pitch_rate_max", 15) == 0);
    CHECK(m.store.saves == 2);
}

// The same through the real Linux queue: a restarted camera app has lost its history, and a
// script that numbers its writes from 1 gets "not_saved" for a valid new setting.
static void write_number_reuse_linux()
{
    Mcu m;
    const auto save = [&](ca_gimbal_mcu_link &app, uint32_t request, const char *name, float value) {
        apcam_gmcu_ipc ipc{};
        ipc.action = APCAM_GMCU_IPC_WRITE;
        ipc.request = request;
        ipc.value = value;
        strcpy(ipc.param.name, name);
        static int result;
        result = 1;
        static Scanner<scan_a8, A8_FRAME_MAX> *scanner;
        Scanner<scan_a8, A8_FRAME_MAX> local(20000);
        scanner = &local;
        bool sent = false;
        for (unsigned i = 0; i < 3000 && result == 1; i++) {
            m.tick();
            uint8_t part[64];
            const size_t n = m.link.pull_camera(part, sizeof(part), m.now_us);
            for (size_t k = 0; k < n; k++) scanner->push(part[k], m.now_us, [&](const Frame &f) {
                app.receive(f.data[10], f.data + 11, f.size - 13U, m.now_us / 1000);
            });
            if (!sent && app.known()) sent = app.submit(ipc, sockaddr_in{}, m.now_us / 1000) == 0;
            app.update(m.now_us / 1000, true, [](void *to, uint8_t c, const uint8_t *d, size_t l) {
                static_cast<Mcu *>(to)->a8(0x09, c, d, l); return 0; }, &m,
                [](void *, const sockaddr_in &, const apcam_gmcu_ipc &reply) { result = reply.result; }, nullptr);
        }
        return result;
    };
    ca_gimbal_mcu_link first, restarted;
    CHECK(save(first, 1, "yaw_rate_max", 20) == 0);
    const int result = save(restarted, 1, "pitch_rate_max", 30);
    printf("  result after camera restart: %d\n", result);
    CHECK(result == 0);
}

// Known flaw: the refusal is remembered after the reason has gone.
static void write_retry_refused()
{
    Mcu m;
    uint8_t r[APCAM_GMCU_WRITE_REPLY_SIZE];
    m.arm(Gimbal::Source::CAMERA);
    m.write(7, "yaw_rate_max", 20);
    CHECK(m.write_reply(r) && r[20] == APCAM_GMCU_BUSY);
    m.controller.disarm();
    m.run(5);
    m.write(7, "yaw_rate_max", 20);
    CHECK(m.write_reply(r) && r[20] == APCAM_GMCU_STORED);
}

// The stored record is unusable. "Stored" must mean stored, not equal to a default in RAM.
static void write_after_corruption()
{
    Stored_Settings bad{};
    bad.layout = 99;
    Mcu m(&bad);
    CHECK(m.settings.failed());
    uint8_t r[APCAM_GMCU_WRITE_REPLY_SIZE];
    apcam_gmcu_param p{};
    CHECK(m.settings.read(0, p));
    m.write(1, p.name, p.value);
    CHECK(m.write_reply(r));
    CHECK(!(r[20] == APCAM_GMCU_STORED && m.store.saves == 0));
}

// A failed save must not be reported as stored when the retry finds nothing to change.
static void write_after_failure()
{
    Mcu m;
    uint8_t r[APCAM_GMCU_WRITE_REPLY_SIZE];
    apcam_gmcu_param p{};
    m.settings.read(0, p);
    m.store.broken = true;
    m.write(1, p.name, p.value / 2);
    CHECK(m.write_reply(r) && r[20] == APCAM_GMCU_STORAGE);
    m.write(2, p.name, NAN);
    CHECK(m.write_reply(r) && r[20] == APCAM_GMCU_RANGE);
    m.settings.read(0, p);
    m.write(3, p.name, p.value);
    CHECK(m.write_reply(r));
    CHECK(!(r[20] == APCAM_GMCU_STORED && m.store.saves == 0));
}

// The pilot's stop outranks the other source's motion.
static void stop_from_other_source()
{
    Mcu m;
    m.arm(Gimbal::Source::CAMERA);
    const uint8_t centre = 2;
    m.a8(0x08, 0x07, &centre, 1);
    m.run(100);
    m.rate(0, 0);
    m.tick();
    CHECK(m.held == 0);
}

int main(int argc, char **argv)
{
    const struct { const char *name; void (*run)(); } cases[] = {
#define C(name) {#name, name}
        C(camera_lockout), C(vehicle_lockout), C(echo_keeps_lease), C(ardupilot_version), C(ardupilot_mode),
        C(ardupilot_angles), C(ardupilot_mavlink), C(second_mavlink_sender), C(attitude_order),
        C(other_vehicle_first), C(sdk_inside_unknown_mavlink),
        C(replay_after_eight), C(reorder_after_stop), C(write_number_reuse), C(write_number_reuse_linux), C(write_retry_refused),
        C(write_after_corruption), C(write_after_failure), C(stop_from_other_source),
    };
    unsigned bad = 0;
    for (const auto &item : cases) {
        if (argc > 1 && strcmp(argv[1], item.name)) continue;
        failures = 0;
        item.run();
        printf("%s %s\n", failures ? "FAIL" : "PASS", item.name);
        bad += failures != 0;
    }
    return bad ? 1 : 0;
}
