// The camera application's real backend and settings queue against the real MCU protocol
// layer and controller, over a pseudo-terminal. Only the motor is modelled.
// With --settings it prints the settings table, which sitl/gimbal_mcu_sim.py must match.
#include <initializer_list>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <stdarg.h>
#include <stdlib.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "camera_app/backend.h"
#include "camera_app/binlog.h"
#include "camera_app/gimbal_mcu_link.h"

#include "binlog_version.h"

#include "../boards/sim_a8/profile.h"
#include "../protocols/adapter.h"
#include "../protocols/core_settings.h"
#include "model_motor.h"
#include "protocol_check.h"

namespace Protocol_Test {
unsigned failures;
unsigned checks;
}  // namespace Protocol_Test
using namespace Protocol_Test;

// The application's logging, which this program does not need.
void ca_log(const char *, ...) {}
void ca_binlog_emit(uint8_t, const void *, size_t) {}
uint64_t ca_binlog_time_us(void) { return 0; }
void ca_binlog_feedback(const struct ca_gimbal_attitude *) {}
void ca_binlog_vendor(uint8_t, const uint8_t *, uint16_t) {}
void ca_binlog_packet(bool, uint8_t, uint8_t, uint32_t, uint16_t, const uint8_t *, size_t, int) {}

static uint64_t real_us()
{
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1000000U + static_cast<uint64_t>(now.tv_nsec) / 1000U;
}

struct Storage : Settings_Storage {
    Stored_Settings kept{};
    unsigned saves = 0;
    bool broken = false;
    bool save(const Stored_Settings &settings) override
    {
        if (broken) {
            return false;
        }
        kept = settings;
        saves++;
        return true;
    }
};

// What the line does to whole frames in one direction.
struct Line {
    int drop = -1;       // command to lose, always
    unsigned lose = 0;   // settings frames to lose
    unsigned cut = 0;    // settings frames to truncate
    bool twice = false;  // deliver settings frames twice
    unsigned settings = 0;
    Scanner<scan_a8, A8_FRAME_MAX> scanner{20000};

    template <typename Out> void pass(const uint8_t *data, size_t size, uint64_t now_us, Out &&out)
    {
        for (size_t i = 0; i < size; i++) {
            scanner.push(data[i], now_us, [&](const Frame &frame) {
                const uint8_t command = frame.data[10];
                const bool setting = command == APCAM_GMCU_PARAM_READ || command == APCAM_GMCU_PARAM_WRITE;
                settings += setting;
                if (command == drop || (setting && lose && lose--)) {
                    return;
                }
                if (setting && cut) {
                    cut--;
                    out(frame.data, frame.size - 5U);
                    return;
                }
                out(frame.data, frame.size);
                if (setting && twice) {
                    out(frame.data, frame.size);
                }
            });
        }
    }
};

static void emit(void *, const uint8_t *, size_t) {}
static int set_bool(void *, bool) { return 0; }
static bool get_bool(void *) { return false; }
static int set_zoom(void *, float) { return 0; }
static float get_zoom(void *) { return 1.0f; }
static int capture(void *) { return 0; }
static int get_byte(void *, uint8_t *) { return -1; }
static int set_byte(void *, uint8_t) { return -1; }

static Config mcu_config(uint32_t boot)
{
    Config config;
    config.boot_id = boot;
    config.build_id = "a8-mcu 0.1 test build-id";  // exactly 24 characters, so no NUL
    return config;
}

struct World {
    // MCU
    Gimbal::Controller controller{};
    Storage storage{};
    Core_Settings settings{controller, Gimbal::sim_a8_profile, Gimbal::sim_a8_gains, storage};
    Link link;
    Reporter reporter{};
    Gimbal::Sample sample{};
    Gimbal::Output output{};
    Motor motor = Motor::WORKING;
    uint64_t start_us = real_us();
    uint64_t now_us = 0;
    bool inhibited_moves = false;
    // Linux
    int master = -1;
    ca_backend *linux_side = nullptr;
    Line to_mcu{}, to_linux{};
    apcam_gmcu_ipc reply{};
    unsigned replies = 0;

    explicit World(const Stored_Settings *stored = nullptr, uint32_t boot = 0xC0FFEE01) : link(mcu_config(boot), &settings)
    {
        CHECK(settings.begin(stored) == Gimbal::Config_Error::NONE);
        sample.valid_axes = sample.calibrated_axes = Gimbal::ALL_AXES;
    }
    ~World()
    {
        stop_linux();
    }

    void start_linux()
    {
        int slave;
        char name[128];
        CHECK(openpty(&master, &slave, name, nullptr, nullptr) == 0);
        termios raw;
        tcgetattr(slave, &raw);
        cfmakeraw(&raw);
        tcsetattr(slave, TCSANOW, &raw);
        fcntl(master, F_SETFL, O_NONBLOCK);
        static bool manual = false;
        ca_backend_config config{};
        config.manual_control = config.manual_command = &manual;
        config.name = "a8";
        config.uart_device = name;
        config.emit = emit;
        config.recording_set = set_bool;
        config.recording_get = get_bool;
        config.zoom_set = set_zoom;
        config.zoom_get = get_zoom;
        config.lens_set = set_bool;
        config.lens_wide = get_bool;
        config.photo_capture = capture;
        config.thermal_gain_get = config.thermal_palette_get = get_byte;
        config.thermal_gain_set = config.thermal_palette_set = set_byte;
        config.inverted_set = set_bool;
        config.orientation = CA_MOUNT_UPRIGHT;
        CHECK(ca_backend_open(&linux_side, &config) == 0);
        close(slave);
    }
    void stop_linux()
    {
        if (linux_side) {
            ca_backend_close(linux_side);
            linux_side = nullptr;
            close(master);
        }
    }

    void tick()
    {
        now_us += 1000;
        sample.time_us = now_us;
        move_joints(motor, output, sample);
        Motion_Command request;
        Gimbal::Command command{};
        if (link.take_disarm()) {
            controller.disarm();
        }
        const bool any = link.take_command(now_us, request);
        if (any) {
            command = controller_command(request);
        }
        controller.step(now_us, sample, any ? &command : nullptr, output);
        inhibited_moves = inhibited_moves || (output.state != Gimbal::State::ACTIVE && output.enabled_axes);
        link.update(now_us, reporter.report(now_us, sample, any ? &command : nullptr, output, Mounting::UPRIGHT,
                                            settings.failed()));
    }

    // MCU time alone, as when Linux has died. Output to the line is discarded.
    void alone(unsigned ms)
    {
        for (; ms; ms--) {
            tick();
            uint8_t part[64];
            link.pull_camera(part, sizeof(part), now_us);
            start_us -= 1000;
        }
    }

    void run(unsigned ms)
    {
        for (const uint64_t end = real_us() + ms * 1000U; real_us() < end;) {
            while (now_us + start_us < real_us()) {
                tick();
                uint8_t part[64];
                const size_t size = link.pull_camera(part, sizeof(part), now_us);
                to_linux.pass(part, size, now_us, [this](const uint8_t *data, size_t length) {
                    CHECK(write(master, data, length) == static_cast<ssize_t>(length));
                });
            }
            uint8_t in[512];
            const ssize_t size = read(master, in, sizeof(in));
            if (size > 0) {
                to_mcu.pass(in, static_cast<size_t>(size), now_us, [this](const uint8_t *data, size_t length) {
                    for (size_t i = 0; i < length; i++) {
                        link.receive_camera(data[i], now_us);
                    }
                });
            }
            pollfd item = {ca_backend_fd(linux_side), POLLIN, 0};
            if (poll(&item, 1, 1) > 0) {
                ca_backend_handle_fd(linux_side);
            }
            mcu().update(linux_ms(), true, ca_backend_send_gimbal_mcu, linux_side, done, this);
        }
    }

    static uint64_t linux_ms() { return real_us() / 1000; }
    ca_gimbal_mcu_link &mcu() { return *ca_backend_gimbal_mcu(linux_side); }
    static void done(void *opaque, const sockaddr_in &, const apcam_gmcu_ipc &answer)
    {
        World &world = *static_cast<World *>(opaque);
        world.reply = answer;
        world.replies++;
    }

    int exchange(const apcam_gmcu_ipc &request)
    {
        const unsigned before = replies;
        const int refused = mcu().submit(request, sockaddr_in{}, linux_ms());
        if (refused) {
            return refused;
        }
        for (unsigned i = 0; i < 400 && replies == before; i++) {
            run(5);
        }
        CHECK(replies == before + 1);
        return reply.result;
    }
    int set(uint32_t number, const char *name, float value)
    {
        apcam_gmcu_ipc request{};
        request.action = APCAM_GMCU_IPC_WRITE;
        request.request = number;
        request.value = value;
        snprintf(request.param.name, sizeof(request.param.name), "%s", name);
        return exchange(request);
    }
    int get(uint8_t index)
    {
        apcam_gmcu_ipc request{};
        request.action = APCAM_GMCU_IPC_READ;
        request.param.index = index;
        return exchange(request);
    }
    void arm(Gimbal::Source source = Gimbal::Source::CAMERA)
    {
        CHECK(controller.arm(source));
        tick();
        CHECK(output.state == Gimbal::State::ACTIVE);
    }
};

static void test_status()
{
    World world;
    world.start_linux();
    apcam_gmcu_ipc request{};
    request.action = APCAM_GMCU_IPC_READ;
    CHECK(world.mcu().submit(request, sockaddr_in{}, World::linux_ms()) == -ENODEV);
    world.run(300);
    const apcam_gmcu_status &status = world.mcu().status();
    CHECK(world.mcu().fresh(World::linux_ms()));
    CHECK(status.state == APCAM_GMCU_READY && status.mode == 255 && status.owner == 0 && status.health == 1);
    CHECK(status.faults == 0 && status.boot_id == 0xC0FFEE01 && status.param_count == 24);
    CHECK(strcmp(status.version, "a8-mcu 0.1 test build-id") == 0);
    CHECK(status.uptime_ms > 0 && status.uptime_ms <= world.now_us / 1000);

    world.arm();
    CHECK(ca_backend_set_gimbal_rates(world.linux_side, 0.0f, 0.5f) == 0);
    world.run(350);
    CHECK(status.state == APCAM_GMCU_ACTIVE && status.mode == 2 && status.owner == APCAM_GMCU_OWNER_CAMERA);
    CHECK(world.sample.angle_rad[YAW_AXIS] > 0.05f);
    world.run(700);  // not repeated, so it has expired
    CHECK(status.state == APCAM_GMCU_ACTIVE && status.mode == 0);
    CHECK(status.health == 1);  // the start-up check, reported as degraded, is over

    // A refusal reaches Linux too: the vehicle owns no lease here.
    Gimbal::Command other{};
    other.receipt_us = world.now_us;
    other.expiry_us = world.now_us + 100000;
    other.source = Gimbal::Source::VEHICLE;
    other.mode = Gimbal::Mode::HOLD;
    other.axes = 7;
    world.run(1);
    world.now_us += 1000;
    world.sample.time_us = world.now_us;
    world.controller.step(world.now_us, world.sample, &other, world.output);
    world.link.update(world.now_us, world.reporter.report(world.now_us, world.sample, &other, world.output, Mounting::UPRIGHT,
                                                          world.settings.failed()));
    world.run(300);
    CHECK(status.flags >> APCAM_GMCU_REFUSAL_SHIFT == static_cast<uint8_t>(Gimbal::Command_Result::LEASE_HELD));
    CHECK((status.flags & 15) == (APCAM_GMCU_CONTROL_FREE | APCAM_GMCU_HAS_DISARM) && status.stop_reason == 0);
    world.run(1000);
    CHECK(status.flags >> APCAM_GMCU_REFUSAL_SHIFT == 0);

    // Real faults from the core's own protection, seen through the real Linux decoder.
    for (const Motor motor : {Motor::STUCK, Motor::REVERSED}) {
        World broken;
        broken.start_linux();
        broken.run(50);
        broken.arm();
        broken.motor = motor;
        CHECK(ca_backend_set_gimbal_angles(broken.linux_side, -0.5f, 0.5f) == 0);
        broken.run(1500);
        const apcam_gmcu_status &seen = broken.mcu().status();
        if (motor == Motor::STUCK) {
            // Held still looks like a hand, so the axis gives way and stays alive.
            CHECK(seen.state == APCAM_GMCU_ACTIVE && seen.health == 2 && seen.faults == 0);
            CHECK(seen.flags & APCAM_GMCU_REDUCED);
            continue;
        }
        CHECK(seen.state == APCAM_GMCU_FAULT && seen.health == 3 && seen.faults == broken.output.fault_bits);
        CHECK(seen.faults & Gimbal::fault_bit(Gimbal::Fault::OPPOSED));
        // A write can neither clear the fault nor slip in behind it.
        CHECK(broken.set(1, "yaw_rate_max", 30) == -EBUSY && broken.storage.saves == 0);
        CHECK(broken.controller.state() == Gimbal::State::FAULT && broken.output.fault_bits == seen.faults);
    }
}

static const char *const expected_names[] = {
    "roll_rate_max",  "roll_accel_max",  "roll_min",  "roll_max",  "roll_centre",  "roll_kp",  "roll_ki",  "roll_kd",
    "pitch_rate_max", "pitch_accel_max", "pitch_min", "pitch_max", "pitch_centre", "pitch_kp", "pitch_ki", "pitch_kd",
    "yaw_rate_max",   "yaw_accel_max",   "yaw_min",   "yaw_max",   "yaw_centre",   "yaw_kp",   "yaw_ki",   "yaw_kd"};

static void test_settings()
{
    World world;
    world.start_linux();
    world.run(300);
    for (uint8_t i = 0; i < 24; i++) {
        CHECK(world.get(i) == 0 && strcmp(world.reply.param.name, expected_names[i]) == 0);
        CHECK(world.reply.param.writable == (i % 8 < 2) && world.reply.param.type == 0);
        CHECK(world.reply.param.value >= world.reply.param.minimum && world.reply.param.value <= world.reply.param.maximum);
    }
    CHECK(world.reply.param.value == Gimbal::sim_a8_gains.axis[YAW_AXIS].kd);
    CHECK(world.get(24) == -ENOENT);
    CHECK(world.get(17) == 0 && strcmp(world.reply.param.unit, "deg/s2") == 0);
    CHECK(world.get(16) == 0 && world.reply.param.value == 60 && world.reply.param.maximum == 60);

    CHECK(world.set(1, "yaw_rate_max", 30) == 0 && world.reply.param.value == 30 && world.reply.param.default_value == 60);
    CHECK(world.storage.saves == 1 && world.storage.kept.rate_max_degs[YAW_AXIS] == 30);
    CHECK(world.set(2, "yaw_rate_max", 30) == 0 && world.storage.saves == 1);
    CHECK(world.set(3, "yaw_rate_max", 60.5f) == -ERANGE && world.set(4, "yaw_rate_max", 0) == -ERANGE);
    CHECK(world.set(5, "yaw_kp", 1) == -EROFS && world.set(6, "yaw_max", 90) == -EROFS);
    // Placeholders of the first simulator, which the core does not have.
    uint32_t number = 10;
    for (const char *name : {"pitch_reversed", "yaw_reversed", "smoothing", "cal_yaw_offset"}) {
        CHECK(world.set(number++, name, 0) == -ENOENT);
    }
    // Linux checks ranges too, so send the MCU what a faulty peer might.
    const auto direct = [&](uint32_t request, const char *name, float value) {
        uint8_t payload[APCAM_GMCU_WRITE_SIZE]{};
        apcam_gmcu_put_u32(payload, request);
        memcpy(payload + 4, name, strlen(name));
        apcam_gmcu_put_float(payload + 20, value);
        CHECK(ca_backend_send_gimbal_mcu(world.linux_side, APCAM_GMCU_PARAM_WRITE, payload, sizeof(payload)) == 0);
        world.run(20);
    };
    for (const float value : {NAN, INFINITY, -INFINITY, 1e9f, -30.0f}) {
        direct(number++, "yaw_rate_max", value);
    }
    direct(number++, "yaw_kp", 5);
    direct(number++, "", 5);
    CHECK(ca_backend_send_gimbal_mcu(world.linux_side, APCAM_GMCU_PARAM_WRITE, nullptr, 0) == 0);
    world.run(20);
    CHECK(world.storage.saves == 1 && world.get(16) == 0 && world.reply.param.value == 30);

    world.storage.broken = true;
    CHECK(world.set(50, "pitch_rate_max", 20) == -EIO);
    world.run(250);
    CHECK(world.mcu().status().health == 2 && world.get(8) == 0 && world.reply.param.value == 60);
    world.storage.broken = false;
    CHECK(world.set(51, "pitch_rate_max", 20) == 0 && world.storage.saves == 2);

    // The controller obeys the new limit, and refuses changes while armed.
    world.run(20);
    world.arm();
    CHECK(world.set(52, "yaw_rate_max", 10) == -EBUSY && world.storage.saves == 2);
    CHECK(world.controller.state() == Gimbal::State::ACTIVE);
    float fastest = 0;
    for (int i = 0; i < 12; i++) {
        CHECK(ca_backend_set_gimbal_rates(world.linux_side, 0.0f, 1.0f) == 0);
        world.run(50);
        fastest = fmaxf(fastest, world.output.setpoint_rads[YAW_AXIS]);
    }
    CHECK(close_to(fastest, rad(30), 1e-3) && !world.inhibited_moves);

    // Kept over a restart. A record that does not fit this build is not used in part.
    World restarted(&world.storage.kept, 2);
    apcam_gmcu_param param;
    CHECK(restarted.settings.read(16, param) && param.value == 30 && !restarted.settings.failed());
    Stored_Settings bad = world.storage.kept;
    bad.accel_max_degss[ROLL_AXIS] = NAN;
    World refused(&bad, 3);
    CHECK(refused.settings.read(16, param) && param.value == 60 && refused.settings.failed());
}

static void test_bad_line()
{
    World world;
    world.start_linux();
    world.run(300);
    world.to_linux.lose = 2;  // the read reply, then later ones
    CHECK(world.set(1, "roll_rate_max", 50) == 0 && world.storage.saves == 1);
    world.to_mcu.twice = world.to_linux.twice = true;
    CHECK(world.set(2, "roll_rate_max", 40) == 0 && world.storage.saves == 2);
    world.to_mcu.twice = world.to_linux.twice = false;
    world.to_mcu.cut = 1;
    world.to_linux.cut = 1;
    CHECK(world.set(3, "roll_rate_max", 35) == 0 && world.storage.saves == 3);
    CHECK(world.link.camera_rx().rejected > 0);

    // The same request again stores nothing. Its number with another value is another request.
    uint8_t payload[APCAM_GMCU_WRITE_SIZE]{};
    apcam_gmcu_put_u32(payload, 3);
    memcpy(payload + 4, "roll_rate_max", 13);
    const auto direct = [&](float value) {
        apcam_gmcu_put_float(payload + 20, value);
        CHECK(ca_backend_send_gimbal_mcu(world.linux_side, APCAM_GMCU_PARAM_WRITE, payload, sizeof(payload)) == 0);
        world.run(50);
    };
    direct(5);
    direct(5);
    CHECK(world.storage.saves == 4 && world.storage.kept.rate_max_degs[ROLL_AXIS] == 5);
    direct(35);
    CHECK(world.storage.saves == 5 && world.storage.kept.rate_max_degs[ROLL_AXIS] == 35);

    // Status stops: once it is stale nothing more is sent.
    world.to_linux.drop = APCAM_GMCU_STATUS;
    world.run(1300);
    CHECK(!world.mcu().fresh(World::linux_ms()));
    const unsigned sent = world.to_mcu.settings;
    CHECK(world.get(0) == -ENOTCONN);
    world.run(300);
    CHECK(world.to_mcu.settings == sent);
    world.to_linux.drop = -1;
    world.run(300);
    CHECK(world.get(0) == 0);
}

// Through the real backend: release of the motors, and the version ArduPilot needs.
static void test_disarm_and_version()
{
    World world;
    world.start_linux();
    world.run(300);
    apcam_gmcu_ipc request{};
    request.action = APCAM_GMCU_IPC_DISARM;
    for (const Gimbal::Source owner : {Gimbal::Source::CAMERA, Gimbal::Source::VEHICLE}) {
        world.arm(owner);
        CHECK(ca_backend_set_gimbal_rates(world.linux_side, 0.0f, 0.5f) == 0);
        world.run(50);
        world.to_linux.drop = APCAM_GMCU_DISARM;  // the first answer is lost
        const unsigned before = world.replies;
        CHECK(world.mcu().submit(request, sockaddr_in{}, World::linux_ms()) == 0);
        CHECK(world.mcu().submit(request, sockaddr_in{}, World::linux_ms()) == -EBUSY);
        world.run(60);
        CHECK(world.controller.state() == Gimbal::State::READY && world.replies == before);
        world.to_linux.drop = -1;
        world.run(300);
        CHECK(world.replies == before + 1 && world.reply.result == 0 && world.reply.action == APCAM_GMCU_IPC_DISARM);
        world.run(250);
        CHECK(world.mcu().status().stop_reason == 1 && world.mcu().status().state == APCAM_GMCU_READY);
    }
    uint8_t out[512];
    for (uint16_t sequence = 1; sequence <= 2; sequence++) {
        uint8_t ask[16];
        const size_t size = build_siyi(ask, sizeof(ask), 1, sequence, 0x01, nullptr, 0);
        for (size_t i = 0; i < size; i++) {
            world.link.receive_external(ask[i], world.now_us);
        }
        world.run(100);
        CHECK(world.link.pull_external(out, sizeof(out), world.now_us) >= 18 && out[7] == 0x01 && out[3] == 8);
    }
    CHECK(out[8] == CA_FIRMWARE_VERSION_PATCH && out[9] == CA_FIRMWARE_VERSION_MINOR && out[10] == CA_FIRMWARE_VERSION_MAJOR);
}

static void test_stock()
{
    World world;
    world.to_linux.drop = APCAM_GMCU_STATUS;  // stock firmware has no such message
    world.start_linux();
    for (int i = 0; i < 15; i++) {
        CHECK(world.get(0) == -ENODEV && world.set(7, "yaw_rate_max", 30) == -ENODEV);
        world.run(100);
    }
    ca_gimbal_attitude pose{};
    CHECK(ca_backend_gimbal_attitude(world.linux_side, &pose));  // the link itself works
    CHECK(world.to_mcu.settings == 0);
    CHECK(world.mcu().motion_error(World::linux_ms()) == 0);
}

// The camera application dies during a move, with no stop sent.
static void test_linux_dies()
{
    {
        World world;
        world.start_linux();
        world.run(50);
        world.arm();
        CHECK(ca_backend_set_gimbal_rates(world.linux_side, 0.0f, 0.5f) == 0);
        world.run(60);
        CHECK(world.output.setpoint_rads[YAW_AXIS] > 0.1f);
        world.alone(450);  // 500 ms after the request the demand must be gone
        CHECK(world.output.setpoint_rads[YAW_AXIS] == 0.0f);
        world.alone(500);  // the joint settles
        const float stopped = world.sample.angle_rad[YAW_AXIS];
        CHECK(world.output.state == Gimbal::State::ACTIVE);
        CHECK(stopped > 0.05f && stopped < 0.5f * 0.6f);
        world.alone(5000);  // the lease ends too, and drives are released
        CHECK(close_to(world.sample.angle_rad[YAW_AXIS], stopped, 2e-3) && world.output.state == Gimbal::State::READY &&
              world.output.enabled_axes == 0);
        // The application returns. Its startup must not resume the move.
        world.stop_linux();
        world.start_linux();
        world.run(400);
        CHECK(close_to(world.sample.angle_rad[YAW_AXIS], stopped, 2e-3) && world.output.state == Gimbal::State::READY);
        world.arm();
        world.run(300);
        CHECK(close_to(world.sample.angle_rad[YAW_AXIS], stopped, 2e-3));
    }
    {
        // A slow angle move that would need far longer than its five seconds.
        World world;
        world.start_linux();
        world.run(300);
        CHECK(world.set(1, "yaw_rate_max", 1) == 0);
        world.run(20);
        world.arm();
        CHECK(ca_backend_set_gimbal_angles(world.linux_side, 0.0f, 1.5f) == 0);
        world.run(60);
        world.alone(4800);
        CHECK(world.output.setpoint_rads[YAW_AXIS] > 0.0f);
        world.alone(200);
        const float stopped = world.sample.angle_rad[YAW_AXIS];
        world.alone(3000);
        CHECK(close_to(world.sample.angle_rad[YAW_AXIS], stopped, 2e-3) && stopped < rad(5.5) && stopped > rad(4));
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--settings")) {
        World world;
        for (uint8_t i = 0; i < world.settings.count(); i++) {
            apcam_gmcu_param param;
            world.settings.read(i, param);
            printf("%s %u %u %.9g %.9g %.9g %s\n", param.name, param.type, param.writable,
                   static_cast<double>(param.default_value), static_cast<double>(param.minimum),
                   static_cast<double>(param.maximum), param.unit);
        }
        return 0;
    }
    struct {
        const char *name;
        void (*run)();
    } const cases[] = {{"linux status", test_status},     {"linux settings", test_settings},
                       {"linux bad line", test_bad_line}, {"linux disarm and version", test_disarm_and_version}, {"linux with stock firmware", test_stock},
                       {"linux dies", test_linux_dies}};
    for (const auto &entry : cases) {
        const unsigned before = failures;
        entry.run();
        printf("%s %s\n", failures == before ? "PASS" : "FAIL", entry.name);
    }
    printf("%u pair checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
