// Behaviour of the protocol layer against bytes from independent encoders.
#include <initializer_list>

#include "../protocols/a8_units.h"
#include "protocol_check.h"
#include "protocol_vectors.h"

namespace Protocol_Test {
unsigned failures;
unsigned checks;
}  // namespace Protocol_Test

using namespace Protocol_Test;
namespace V = Vectors;

// Published examples from the SIYI SDK manual.
static const uint8_t manual_pose[] = {0x55, 0x66, 0x01, 0x00, 0x00, 0x00, 0x00, 0x0d, 0xe8, 0x05};
static const uint8_t manual_center[] = {0x55, 0x66, 0x01, 0x01, 0x00, 0x00, 0x00, 0x08, 0x01, 0xd1, 0x12};
static const uint8_t manual_rate[] = {0x55, 0x66, 0x01, 0x02, 0x00, 0x00, 0x00, 0x07, 0x64, 0x64, 0x3d, 0xcf};
static const uint8_t manual_angle[] = {0x55, 0x66, 0x01, 0x04, 0x00, 0x00, 0x00, 0x0e,
                                       0x00, 0x00, 0xff, 0xa6, 0x3b, 0x11};
// Captured on an A8 external UART, camera_app/tests/test_a8_delegated.py.
static const uint8_t captured_delegation[] = {0xaa, 0x09, 0x02, 0x0a, 0xd3, 0x24, 0x23, 0x2e,
                                              0x2c, 0x6b, 0x35, 0x55, 0x66, 0x01, 0x00, 0x00,
                                              0x02, 0x64, 0x0a, 0x81, 0xdc, 0x70, 0x03};

static Mounting mounting_of(int direction) { return static_cast<Mounting>(direction); }

static void silence(Rig &rig)
{
    rig.camera(V::private_0d_off);
    rig.drain(true);
}

static void expect_motion(Rig &rig, const V::Motion &row, Link_Source source, uint32_t lifetime)
{
    Motion_Command command{};
    CHECK(rig.motion(command));
    CHECK(command.source == source);
    CHECK(command.motion == (row.rate ? Motion::RATE : Motion::ANGLE));
    CHECK(command.axes == POINTING_AXES && command.earth_axes == 0);
    CHECK(command.receipt_us == rig.now_us && command.expiry_us == rig.now_us + lifetime);
    // The simulator also applies A8 travel, which is the controller's job here.
    const float *got = row.rate ? command.rate_rads : command.angle_rad;
    double pitch = got[PITCH_AXIS];
    if (!row.rate) {
        pitch = fmax(rad(-90), fmin(rad(25), pitch));
    }
    if (!close_to(got[YAW_AXIS], rad(row.yaw_deg), 1e-5) || !close_to(pitch, rad(row.pitch_deg), 1e-5)) {
        printf("  %s: yaw %f pitch %f\n", row.name, got[YAW_AXIS] / rad(1), pitch / rad(1));
        CHECK(!"wire value decoded to the wrong joint target");
    }
    CHECK(rig.still());
}

static void test_motion_vectors()
{
    for (const V::Motion &row : V::motion) {
        const uint32_t lifetime = row.rate ? 500000 : 5000000;
        Rig camera(mounting_of(row.direction));
        camera.camera(row.priv, row.priv_size);
        expect_motion(camera, row, Link_Source::CAMERA, lifetime);
        Rig external(mounting_of(row.direction));
        external.external(row.sdk, row.sdk_size);
        expect_motion(external, row, Link_Source::VEHICLE, lifetime);
    }
}

static void test_manual_examples()
{
    Rig rig;
    Motion_Command command;
    rig.external(manual_rate);
    CHECK(rig.motion(command) && command.motion == Motion::RATE);
    CHECK(close_to(command.rate_rads[YAW_AXIS], rad(89), 1e-5));
    CHECK(close_to(command.rate_rads[PITCH_AXIS], rad(74), 1e-5));
    rig.external(manual_center);
    CHECK(rig.motion(command) && command.motion == Motion::CENTER && command.axes == POINTING_AXES);
    rig.external(manual_pose);
    CHECK(rig.still());
    // The manual's angle example holds -2278.5 degrees as documented, so it is refused.
    const uint32_t malformed = rig.link.counters().malformed;
    rig.external(manual_angle);
    CHECK(rig.still() && rig.link.counters().malformed == malformed + 1);
}

static void test_replies()
{
    for (int direction = 1; direction <= 2; direction++) {
        const bool up = direction == 1;
        Rig rig(mounting_of(direction));
        silence(rig);
        rig.advance(1000);
        rig.external(V::pose_request_sdk);
        Bytes &sdk = rig.drain(false);
        CHECK(up ? sdk.is(V::pose_1_sdk_reply) : sdk.is(V::pose_2_sdk_reply));
        rig.status.pose_us = rig.now_us;
        rig.link.update(rig.now_us, rig.status);
        if (up) {
            rig.external(V::angle_1_1_sdk);
            CHECK(rig.drain(false).is(V::angle_1_reply));
        } else {
            rig.external(V::angle_2_1_sdk);
            CHECK(rig.drain(false).is(V::angle_2_reply));
        }
    }
    // First private reply of a new link, so the private sequence is 1 as in the vectors.
    {
        Config config;
        config.pose_max_age_us = 1000000;
        for (int direction = 1; direction <= 2; direction++) {
            Rig rig(mounting_of(direction), config);
            Bytes &stream = rig.drain(true);
            CHECK(direction == 1 ? stream.is(V::pose_1_private_50) : stream.is(V::pose_2_private_50));
        }
    }
    {
        struct Case {
            const uint8_t *request;
            size_t request_size;
            const uint8_t *reply;
            size_t reply_size;
            Mounting mounting;
        };
        const Case cases[] = {
            {V::private_15, sizeof(V::private_15), V::reply_15_mode2, sizeof(V::reply_15_mode2), Mounting::UPRIGHT},
            {V::private_17, sizeof(V::private_17), V::reply_17_0, sizeof(V::reply_17_0), Mounting::UNKNOWN},
            {V::private_17, sizeof(V::private_17), V::reply_17_1, sizeof(V::reply_17_1), Mounting::UPRIGHT},
            {V::private_17, sizeof(V::private_17), V::reply_17_2, sizeof(V::reply_17_2), Mounting::INVERTED},
            {V::pose_request_private, sizeof(V::pose_request_private), V::pose_1_tunnel_reply,
             sizeof(V::pose_1_tunnel_reply), Mounting::UPRIGHT},
            {V::pose_request_private, sizeof(V::pose_request_private), V::pose_2_tunnel_reply,
             sizeof(V::pose_2_tunnel_reply), Mounting::INVERTED},
        };
        for (const Case &entry : cases) {
            Rig rig(Mounting::UNKNOWN);  // nothing streamed yet, so the sequence is unused
            rig.camera(V::private_0d_off);
            rig.status.mounting = entry.mounting;
            rig.link.update(rig.now_us, rig.status);
            rig.camera(entry.request, entry.request_size);
            Bytes &out = rig.drain(true);
            size_t expected = entry.reply_size;
            CHECK(out.size == expected);
            // The simulator numbers tunnel replies from 1 as well.
            CHECK(memcmp(out.data, entry.reply, expected) == 0);
        }
    }
    Rig rig;
    rig.external(V::sdk_mode_request);
    CHECK(rig.drain(false).is(V::sdk_mode_reply));
    rig.external(V::sdk_set_mode);  // refused: the reply still states the actual mode
    CHECK(rig.drain(false).is(V::sdk_mode_reply));
    CHECK(rig.link.counters().delegated == 0);
    rig.external(V::rate_1_0_sdk);
    CHECK(rig.drain(false).is(V::rate_sdk_reply));
    silence(rig);
    rig.camera(V::private_14);  // no known reply
    CHECK(rig.drain(true).none() && rig.link.counters().unsupported == 1);
}

static void test_presets()
{
    struct Expect {
        Motion motion;
        uint8_t axes;
    };
    const Expect expected[] = {{Motion::CENTER, POINTING_AXES},
                               {Motion::ANGLE, POINTING_AXES},
                               {Motion::CENTER, 1U << YAW_AXIS},
                               {Motion::ANGLE, 1U << PITCH_AXIS}};
    const uint8_t *priv[] = {V::preset_1_private, V::preset_2_private, V::preset_3_private, V::preset_4_private};
    const uint8_t *sdk[] = {V::preset_1_sdk, V::preset_2_sdk, V::preset_3_sdk, V::preset_4_sdk};
    for (int direction = 1; direction <= 2; direction++) {
        Rig rig(mounting_of(direction));
        for (int i = 0; i < 4; i++) {
            for (int path = 0; path < 2; path++) {
                Motion_Command command{};
                if (path) {
                    rig.camera(priv[i], sizeof(V::preset_1_private));
                } else {
                    rig.external(sdk[i], sizeof(V::preset_1_sdk));
                }
                CHECK(rig.motion(command));
                CHECK(command.motion == expected[i].motion && command.axes == expected[i].axes);
                if (command.motion == Motion::ANGLE) {
                    CHECK(close_to(command.angle_rad[PITCH_AXIS], rad(-90), 1e-5) && command.angle_rad[YAW_AXIS] == 0);
                }
            }
        }
        rig.drain(false);
        rig.camera(V::preset_0_private);
        rig.camera(V::preset_5_private);
        rig.external(V::preset_0_sdk);
        rig.external(V::preset_5_sdk);
        CHECK(rig.still() && rig.drain(false).none());
        rig.external(V::preset_1_sdk);
        CHECK(rig.drain(false).is(V::preset_sdk_reply));
    }
}

static void readdress(uint8_t *frame, size_t total, unsigned source, unsigned group);

template <size_t N> static void refuse(const uint8_t (&bytes)[N], bool to_camera)
{
    Rig rig;
    silence(rig);
    to_camera ? rig.camera(bytes) : rig.external(bytes);
    CHECK(rig.still());
    CHECK(rig.drain(true).none());
    CHECK(rig.drain(false).none());
    // The next valid frame is accepted straight after.
    if (to_camera) {  // numbered after every vector, as it would be
        const uint8_t full[] = {100, 100};
        uint8_t next[32];
        const size_t total = build_a8(next, sizeof(next), 8, 0x200, 0x06, full, sizeof(full));
        readdress(next, total, 0x2c, 0x6b);
        rig.camera(next, total);
    } else {
        rig.external(V::rate_1_0_sdk);
    }
    CHECK(!rig.still());
}

static void test_refused_frames()
{
    refuse(V::bad_rate_range, true);
    refuse(V::bad_rate_length, true);
    refuse(V::bad_destination, true);
    refuse(V::bad_source, true);
    refuse(V::bad_link, true);
    refuse(V::bad_flags, true);
    refuse(V::bad_tunnel_trailing, true);
    refuse(V::bad_sdk_ack, false);
    refuse(V::bad_sdk_rate_length, false);
    refuse(V::bad_sdk_rate_range, false);
    refuse(V::bad_sdk_angle_length, false);
    const uint8_t oversized[] = {0x55, 0x66, 0x01, 0xff, 0xff, 0x00, 0x00, 0x07, 0x64, 0x64};
    refuse(oversized, false);
}

// Every single-bit error and every truncation, each followed at once by a valid frame.
static void damage(const uint8_t *frame, size_t size, const uint8_t *next, size_t next_size, bool to_camera)
{
    uint8_t copy[300];
    for (size_t bit = 0; bit < size * 8; bit++) {
        memcpy(copy, frame, size);
        copy[bit / 8] ^= static_cast<uint8_t>(1U << (bit % 8));
        Rig rig;
        to_camera ? rig.camera(copy, size) : rig.external(copy, size);
        rig.advance(60000);
        CHECK(rig.still());
        to_camera ? rig.camera(copy, size) : rig.external(copy, size);
        to_camera ? rig.camera(next, next_size) : rig.external(next, next_size);
        rig.advance(60000);
        Motion_Command command{};
        CHECK(rig.motion(command) && command.motion == Motion::ANGLE && rig.still());
    }
    for (size_t length = 1; length < size; length++) {
        Rig rig;
        to_camera ? rig.camera(frame, length) : rig.external(frame, length);
        rig.advance(60000);
        CHECK(rig.still());
        to_camera ? rig.camera(frame, length) : rig.external(frame, length);
        to_camera ? rig.camera(next, next_size) : rig.external(next, next_size);
        rig.advance(60000);
        Motion_Command command{};
        CHECK(rig.motion(command) && command.motion == Motion::ANGLE && rig.still());
    }
}

static void test_damage()
{
    damage(V::rate_1_0_private, sizeof(V::rate_1_0_private), V::angle_1_1_private, sizeof(V::angle_1_1_private), true);
    damage(V::rate_1_0_sdk, sizeof(V::rate_1_0_sdk), V::angle_1_1_sdk, sizeof(V::angle_1_1_sdk), false);
}

static void test_timeout()
{
    Rig rig;
    const size_t half = sizeof(V::rate_1_0_private) / 2;
    rig.camera(V::rate_1_0_private, half);
    rig.now_us += 30000;  // longer than the allowed pause: the halves are unrelated
    rig.camera(V::rate_1_0_private + half, sizeof(V::rate_1_0_private) - half);
    rig.advance(100000);
    CHECK(rig.still() && rig.link.camera_rx().timeouts >= 1);
    for (size_t i = 0; i < sizeof(V::rate_1_0_private); i++) {
        rig.link.receive_camera(V::rate_1_0_private[i], rig.now_us += 1000);
    }
    CHECK(!rig.still());
}

static void test_no_replay()
{
    Rig rig;
    Motion_Command command;
    rig.camera(V::angle_1_1_private);
    CHECK(rig.motion(command) && rig.still());
    rig.camera(V::angle_1_1_private);  // delivered twice, inside the tunnel
    CHECK(rig.still() && rig.link.counters().duplicates == 1);
    rig.camera(V::rate_1_0_private);
    CHECK(rig.motion(command));
    rig.camera(V::rate_1_0_private);
    CHECK(rig.still() && rig.link.counters().duplicates == 2);
    rig.camera(V::angle_1_1_private);  // late, so older than what has run
    CHECK(rig.still() && rig.link.counters().duplicates == 3);
    rig.camera(V::stop_private);
    CHECK(rig.motion(command) && command.motion == Motion::HOLD);
    rig.camera(V::stop_private);  // a stop is never filtered
    CHECK(rig.motion(command) && command.motion == Motion::HOLD);
    rig.external(V::stop_sdk);
    CHECK(rig.motion(command) && command.motion == Motion::HOLD && command.source == Link_Source::VEHICLE);

    // A request nobody took in time is gone, also after the link comes back.
    rig.external(V::rate_1_0_sdk);
    rig.advance(500000);
    CHECK(rig.still() && rig.link.counters().expired >= 1);
    rig.external(V::rate_1_0_sdk);
    rig.now_us += 499999;
    CHECK(rig.motion(command));

    // Only the newest request survives, and a late stop beats the motion before it.
    rig.external(V::rate_1_0_sdk);
    rig.external(V::stop_sdk);
    CHECK(rig.motion(command) && command.motion == Motion::HOLD && rig.still());
    CHECK(rig.link.counters().superseded == 1);

    // Two sources stay apart and arrive in order.
    rig.external(V::rate_1_0_sdk);
    rig.now_us += 10;
    rig.camera(V::angle_1_2_private);
    CHECK(rig.motion(command) && command.source == Link_Source::VEHICLE);
    CHECK(rig.motion(command) && command.source == Link_Source::CAMERA);

    // An unknown mounting has no angle mapping, so the request can only start and centre.
    Rig lost(Mounting::UNKNOWN);
    lost.camera(V::angle_1_1_private);
    CHECK(lost.motion(command) && command.motion == Motion::CENTER);
    CHECK(lost.still());

    // Motors latched off: every request is refused, and the attitude status says motor error.
    Rig off;
    off.status.motors_latched = true;
    off.link.update(off.now_us, off.status);
    off.external(V::rate_1_0_sdk);
    off.camera(V::angle_1_1_private);
    CHECK(off.still() && off.link.counters().refused == 2);
    uint8_t attitude[ATTITUDE_STATUS_SIZE];
    encode_attitude_status(attitude, off.status, 0);
    CHECK(get_u32(attitude + 32) == 32);
}

static void learn(Rig &rig);

static void test_keep_alive()
{
    Rig rig;
    Motion_Command command;
    rig.camera(V::private_17);
    CHECK(rig.link.take_command(rig.now_us, command) && command.motion == Motion::KEEP_ALIVE);
    rig.camera(V::private_17);
    CHECK(!rig.link.take_command(rig.now_us, command));
    rig.now_us += 100000;
    rig.camera(V::bad_source);
    CHECK(!rig.link.take_command(rig.now_us, command));
    rig.camera(V::private_17);
    CHECK(rig.link.take_command(rig.now_us, command) && command.axes == 0);
}

// The vehicle is present while it asks, not while replies or other systems are heard.
static void test_vehicle_keep_alive()
{
    Rig rig;
    learn(rig);
    Motion_Command command;
    const auto present = [&] {
        const bool any = rig.link.take_command(rig.now_us, command);
        rig.now_us += 100000;
        return any && command.motion == Motion::KEEP_ALIVE && command.source == Link_Source::VEHICLE && !command.takeover;
    };
    present();
    rig.external(V::pose_request_sdk);
    CHECK(present() && command.expiry_us == command.receipt_us + 1000000);
    rig.external(V::bad_sdk_ack);  // a reply, such as our own echoed
    CHECK(!present());
    rig.external(V::gcs_heartbeat);
    CHECK(!present());
    rig.external(V::fc_heartbeat);
    CHECK(present());
}

// Rates and a pose on the other side of zero. ArduPilot and the SIYI manual: yaw left is
// positive upright and right inverted, tenths of a degree, in the order yaw, pitch, roll.
static void test_rates_reported()
{
    for (const Mounting mounting : {Mounting::UPRIGHT, Mounting::INVERTED}) {
        Status status{};
        status.mounting = mounting;
        const double rates[] = {1.5, -20, 33};
        for (int i = 0; i < 3; i++) {
            status.rate_rads[i] = static_cast<float>(rad(rates[i]));
        }
        status.angle_rad[YAW_AXIS] = static_cast<float>(rad(-30));
        uint8_t out[12], message[ATTITUDE_STATUS_SIZE];
        CHECK(sdk_pose(status, out));
        const int sign = mounting == Mounting::UPRIGHT ? 1 : -1;
        CHECK(get_i16(out + 6) == -330 * sign && get_i16(out + 8) == -200 * sign && abs(get_i16(out + 10)) == 15);
        CHECK(get_i16(out) == 300 * sign);
        if (mounting == Mounting::UPRIGHT) {
            CHECK(get_i16(out + 10) == 15);
            CHECK(private_pose(status, out) && get_i16(out) == 3300 && get_i16(out + 2) == 0);  // 0 to 360, right positive
        }
        encode_attitude_status(message, status, 0);
        for (int i = 0; i < 3; i++) {
            CHECK(close_to(get_float(message + 20 + 4 * i), rad(rates[i]), 1e-6));
        }
    }
}

// What counts as the same frame again: number and contents, for a second, over seven others.
static void test_duplicate_rules()
{
    Rig rig;
    Motion_Command command;
    const auto tunnel = [&](uint16_t outer, uint8_t opcode, std::initializer_list<uint8_t> data) {
        uint8_t sdk[32], frame[64];
        const size_t size = build_siyi(sdk, sizeof(sdk), 1, 5, opcode, data.begin(), data.size());
        const size_t total = build_a8(frame, sizeof(frame), 8, outer, 0x16, sdk, size);
        readdress(frame, total, 0x2c, 0x6b);
        rig.camera(frame, total);
        return rig.motion(command);
    };
    CHECK(tunnel(100, 0x07, {50, 0}));
    CHECK(!tunnel(100, 0x07, {50, 0}));
    CHECK(tunnel(101, 0x07, {50, 0}));  // the same request in a new frame is a new request
    CHECK(tunnel(102, 0x07, {0, 0}) && command.motion == Motion::HOLD);
    CHECK(!tunnel(101, 0x07, {50, 0}) && !tunnel(99, 0x08, {1}) && !tunnel(98, 0x0e, {0, 0, 0, 0}));
    CHECK(tunnel(90, 0x07, {0, 0}) && command.motion == Motion::HOLD);  // a stop is never late
    CHECK(!tunnel(95, 0x07, {50, 0}));                                  // nor does it turn back the count
    rig.now_us += 1000000;
    CHECK(tunnel(3, 0x07, {50, 0}));  // a restarted camera
    CHECK(tunnel(0xffff, 0x07, {0, 0}));
    rig.now_us += 1000000;
    CHECK(tunnel(0xffff, 0x07, {50, 0}) && tunnel(0, 0x07, {50, 0}) && !tunnel(0xffff, 0x07, {50, 0}));

    // Delegated actions, such as the recording toggle.
    const auto record = [&](uint16_t sequence) {
        uint8_t sdk[32];
        const uint8_t toggle = 2;
        const uint32_t before = rig.link.counters().delegated;
        rig.external(sdk, build_siyi(sdk, sizeof(sdk), 1, sequence, 0x0c, &toggle, 1));
        return rig.link.counters().delegated - before;
    };
    for (uint16_t i = 1; i <= 8; i++) {
        CHECK(record(i) == 1);
    }
    for (uint16_t i = 1; i <= 8; i++) {
        CHECK(record(i) == 0);
    }
    rig.now_us += 1000000;
    CHECK(record(1) == 1);
}

static void test_stale_pose()
{
    Rig rig;
    silence(rig);
    rig.fresh = false;
    rig.now_us = rig.status.pose_us + 100001;
    rig.external(V::pose_request_sdk);
    CHECK(rig.drain(false).none());
    rig.status.pose_us = rig.now_us;
    rig.status.angle_rad[0] = NAN;
    rig.link.update(rig.now_us, rig.status);
    rig.external(V::pose_request_sdk);
    CHECK(rig.drain(false).none());
}

static void test_delegation()
{
    {
        Rig rig(Mounting::UNKNOWN);
        rig.external(V::record_sdk);
        rig.external(V::record_sdk);  // a duplicate must not stop the recording again
        CHECK(rig.drain(true).is(V::record_private));
        CHECK(rig.link.counters().delegated == 1 && rig.link.counters().duplicates == 1);
        CHECK(rig.drain(false).none());
    }
    {
        Rig rig(Mounting::UNKNOWN);
        rig.external(V::query_0a_sdk);
        Bytes &out = rig.drain(true);
        CHECK(out.is(V::query_0a_private));
        CHECK(memcmp(out.data + 11, captured_delegation + 11, 10) == 0 &&
              memcmp(out.data, captured_delegation, 5) == 0 &&
              memcmp(out.data + 7, captured_delegation + 7, 4) == 0);
        rig.camera(V::answer_private);
        CHECK(rig.drain(false).is(V::answer_sdk));
        rig.camera(V::answer_private_wrong_flags);
        rig.camera(V::loop_private);
        CHECK(rig.drain(false).none());
        CHECK(rig.drain(true).none());
    }
}

static void learn(Rig &rig)
{
    rig.external(V::fc_heartbeat);
    silence(rig);
}

static void test_camera_mavlink()
{
    Rig rig(Mounting::UNKNOWN);
    rig.camera(V::camera_small_private);
    CHECK(rig.drain(false).is(V::camera_small));
    // Nothing leaves until both fragments are in, and then all of it does.
    rig.camera(V::large_private_1);
    CHECK(rig.drain(false).none());
    rig.camera(V::large_private_2);
    CHECK(rig.drain(false).is(V::large));
    // A lost second fragment does not damage the next packet.
    rig.camera(V::large_private_1);
    rig.advance(300000);
    rig.camera(V::camera_small_private);
    CHECK(rig.drain(false).is(V::camera_small));
    rig.camera(V::large_private_1);
    rig.camera(V::camera_small_private);
    rig.advance(300000);
    CHECK(rig.drain(false).is(V::camera_small));
    rig.camera(V::impostor_private);
    CHECK(rig.drain(false).none());

    Rig forward(Mounting::UNKNOWN);
    forward.external(V::large);
    CHECK(forward.drain(true).is(V::large_forward));
    CHECK(forward.link.counters().forwarded == 1);
    CHECK(forward.still());

    // SDK bytes inside a valid MAVLink packet are data, not commands.
    Rig hidden;
    hidden.external(V::hidden_motion);
    CHECK(hidden.still() && hidden.link.counters().forwarded == 1);
}

static void expect_attitude(const uint8_t *frame, size_t size, double roll, double pitch, double yaw, uint8_t earth)
{
    Rig rig;
    learn(rig);
    rig.external(frame, size);
    Motion_Command command{};
    CHECK(rig.motion(command) && command.motion == Motion::ANGLE && command.axes == ALL_AXES_MASK);
    // The message means yaw, pitch, roll. The joints turn yaw, roll, pitch to the same pose.
    const double sr = sin(rad(roll)), cr = cos(rad(roll)), sp = sin(rad(pitch)), cp = cos(rad(pitch));
    const double sy = sin(rad(yaw)), cy = cos(rad(yaw));
    CHECK(close_to(command.angle_rad[0], asin(sr * cp), 1e-5) && close_to(command.angle_rad[1], atan2(sp, cr * cp), 1e-5) &&
          close_to(command.angle_rad[2], atan2(cr * sy - sr * sp * cy, sr * sp * sy + cr * cy), 1e-5));
    CHECK(command.earth_axes == earth && command.source == Link_Source::VEHICLE);
    CHECK(rig.drain(true).none());  // not passed to the camera as well
}

template <size_t N> static void refuse_attitude(const uint8_t (&frame)[N])
{
    Rig rig;
    learn(rig);
    const Link_Counters before = rig.link.counters();
    rig.external(frame);
    CHECK(rig.still());
    const Link_Counters &after = rig.link.counters();
    CHECK(after.malformed + after.misaddressed == before.malformed + before.misaddressed + 1);
}

static void test_set_attitude()
{
    expect_attitude(V::sa_vehicle, sizeof(V::sa_vehicle), 3, -20, 30, 0);
    expect_attitude(V::sa_broadcast, sizeof(V::sa_broadcast), 3, -20, 30, 0);
    expect_attitude(V::sa_lock, sizeof(V::sa_lock), 0, -20, 30, 7);
    expect_attitude(V::sa_follow, sizeof(V::sa_follow), 0, -20, 30, 3);

    Rig rig;
    rig.external(V::sa_vehicle);
    CHECK(rig.still());  // no identity yet, so nothing can be addressed to us
    learn(rig);
    Motion_Command command{};
    rig.external(V::sa_rates);
    CHECK(rig.motion(command) && command.motion == Motion::RATE && command.axes == POINTING_AXES);
    CHECK(command.rate_rads[1] == 0.25f && command.rate_rads[2] == -0.5f && command.rate_rads[0] == 0);
    CHECK(command.expiry_us == command.receipt_us + 500000);
    rig.external(V::sa_zero_rates);
    CHECK(rig.motion(command) && command.motion == Motion::HOLD && command.axes == ALL_AXES_MASK);
    rig.external(V::sa_retract_garbage);
    CHECK(rig.motion(command) && command.motion == Motion::CENTER);
    rig.external(V::sa_neutral);
    CHECK(rig.motion(command) && command.motion == Motion::CENTER);

    refuse_attitude(V::sa_bad_nothing);
    refuse_attitude(V::sa_bad_partial);
    refuse_attitude(V::sa_bad_norm);
    refuse_attitude(V::sa_bad_zero);
    refuse_attitude(V::sa_bad_inf);
    refuse_attitude(V::sa_bad_both);
    refuse_attitude(V::sa_bad_frames);
    refuse_attitude(V::sa_bad_system);
    refuse_attitude(V::sa_bad_component);
}

static Config fixed_identity()
{
    Config config;
    config.system_id = 1;
    config.firmware_version = 0x00010203;
    config.hardware_version = 7;
    config.uid = 0x0102030405060708;
    return config;
}

// A link whose first MAVLink packet is the one under test, at 3000 ms.
struct Quiet : Rig {
    Quiet() : Rig(Mounting::UPRIGHT, automatic())
    {
        now_us = 3000000;
    }
    static Config automatic()
    {
        Config config = fixed_identity();
        config.system_id = 0;
        return config;
    }
    template <size_t N> void ask(const uint8_t (&request)[N])
    {
        // Learn the identity without update(), which would send a heartbeat first.
        external(V::fc_heartbeat);
        external(request);
    }
};

template <size_t A> static bool begins(const Bytes &out, const uint8_t (&first)[A])
{
    return out.size >= A && memcmp(out.data, first, A) == 0;
}

static void test_device_messages()
{
    {
        Quiet rig;
        rig.ask(V::request_info);
        Bytes &out = rig.drain(false);
        CHECK(begins(out, V::out_info_0));
        CHECK(out.size == sizeof(V::out_info_0) + sizeof(V::out_ack_512_ok_1) &&
              memcmp(out.data + sizeof(V::out_info_0), V::out_ack_512_ok_1, sizeof(V::out_ack_512_ok_1)) == 0);
    }
    {
        Quiet rig;
        rig.ask(V::request_info_v1);
        CHECK(begins(rig.drain(false), V::out_info_0));
    }
    {
        Quiet rig;
        rig.ask(V::request_info_broadcast);
        CHECK(rig.drain(false).is(V::out_info_0));
        CHECK(rig.link.counters().forwarded == 2);  // the camera hears broadcasts too
    }
    {
        Quiet rig;
        rig.ask(V::request_other);
        CHECK(rig.drain(false).is(V::out_ack_512_unsupported_0));
    }
    {
        Quiet rig;
        rig.ask(V::command_other);
        CHECK(rig.drain(false).is(V::out_ack_400_unsupported_0));
    }
    {
        Quiet rig;
        rig.ask(V::request_camera);
        CHECK(rig.drain(false).none() && rig.link.counters().forwarded == 2);
    }
    {
        Quiet rig;
        rig.ask(V::interval_status_20hz);
        CHECK(rig.drain(false).is(V::out_ack_511_ok_0));
    }
    {
        Rig rig(Mounting::UPRIGHT, fixed_identity());
        CHECK(begins(rig.drain(false), V::out_heartbeat_0));
        Rig faulted(Mounting::UPRIGHT);
        faulted.external(V::gcs_heartbeat);
        faulted.advance(3000);
        CHECK(faulted.drain(false).none());  // a ground station is not the vehicle
        faulted.external(V::fc_heartbeat_v1);
        faulted.status.faulted = true;
        faulted.status.fault_bits = 0x0001E000;  // opposed, stalled, tracking and sensor mismatch
        faulted.link.update(faulted.now_us, faulted.status);
        CHECK(begins(faulted.drain(false), V::out_heartbeat_fault));
    }
}

static unsigned count_messages(const Bytes &out, unsigned id)
{
    unsigned found = 0;
    for (size_t at = 0; at + 12 <= out.size;) {
        CHECK(out.data[at] == 0xfd);
        found += (out.data[at + 7] | (out.data[at + 8] << 8)) == static_cast<int>(id);
        at += 12U + out.data[at + 1];
    }
    return found;
}

static Bytes &run(Rig &rig, uint32_t ms)
{
    static Bytes all;
    all.size = 0;
    for (uint32_t i = 0; i < ms; i++) {
        rig.advance(1000);
        all.size += rig.link.pull_external(all.data + all.size, 32, rig.now_us);
    }
    return all;
}

static void test_telemetry()
{
    Rig rig(Mounting::UPRIGHT, fixed_identity());
    Bytes &out = run(rig, 10000);
    const unsigned beats = count_messages(out, 0);
    CHECK(beats == 10 || beats == 11);
    const unsigned poses = count_messages(out, 285);
    CHECK(poses >= 99 && poses <= 101);
    for (size_t at = 0; at + 12 <= out.size; at += 12U + out.data[at + 1]) {
        if (out.data[at + 7] == (285 & 0xff) && out.data[at + 8] == 1) {
            const uint8_t *payload = out.data + at + 10;
            for (int i = 0; i < 4; i++) {
                float q;
                memcpy(&q, payload + 4 + 4 * i, 4);
                CHECK(close_to(q, i == 1 ? q : V::status_q[i], 0.1));
            }
            CHECK(get_u16(payload + 36) == 32);
            break;
        }
    }
    rig.external(V::interval_status_off);
    run(rig, 100);
    CHECK(count_messages(run(rig, 3000), 285) == 0);
    rig.external(V::interval_status_20hz);
    run(rig, 100);
    const unsigned faster = count_messages(run(rig, 2000), 285);
    CHECK(faster >= 39 && faster <= 41);

    // The quaternion, exactly, with all three angles set.
    Status status{};
    status.angle_rad[0] = static_cast<float>(rad(2));
    status.angle_rad[1] = static_cast<float>(rad(-34));
    status.angle_rad[2] = static_cast<float>(rad(12));
    uint8_t payload[ATTITUDE_STATUS_SIZE];
    encode_attitude_status(payload, status, 1);
    for (int i = 0; i < 4; i++) {
        CHECK(close_to(get_float(payload + 4 + 4 * i), V::status_q[i], 1e-6));
    }

    // The camera stream follows 6B/0D.
    Rig camera;
    silence(camera);
    camera.advance(1000000);
    CHECK(camera.drain(true).none());
    camera.camera(V::private_0d_10hz);
    static Bytes sent;
    sent.size = 0;
    for (int i = 0; i < 1000; i++) {
        camera.advance(1000);
        sent.size += camera.link.pull_camera(sent.data + sent.size, 64, camera.now_us);
    }
    unsigned poses_sent = 0, statuses = 0;
    for (size_t at = 0; at + 13 <= sent.size; at += 13U + sent.data[at + 3]) {
        poses_sent += sent.data[at + 10] == 0x50;
        statuses += sent.data[at + 10] == 0x60;
    }
    CHECK(poses_sent >= 9 && poses_sent <= 11);
    CHECK(statuses >= 4 && statuses <= 6);
}

static void test_sequence()
{
    Rig rig;
    static Bytes out;
    for (int i = 0; i < 20; i++) {
        rig.camera(V::private_17);
        rig.advance(50000);
    }
    rig.raw(true, out, 500000);
    unsigned expected = 1;
    for (size_t at = 0; at + 13 <= out.size; at += 13U + out.data[at + 3]) {
        // Replies overtake telemetry, so numbers may arrive out of order but never repeat.
        unsigned same = 0;
        for (size_t other = 0; other + 13 <= out.size; other += 13U + out.data[other + 3]) {
            same += get_u16(out.data + other + 5) == get_u16(out.data + at + 5);
        }
        CHECK(same == 1);
        expected++;
    }
    CHECK(expected > 20);
}

static void test_queues()
{
    Tx_Queue<64, 64, 64> queue(1000000, 1000000);
    uint8_t a[20], b[20], c[20], out[100];
    memset(a, 'a', sizeof(a));
    memset(b, 'b', sizeof(b));
    memset(c, 'c', sizeof(c));
    uint64_t now = 1000000;
    queue.pull(out, 0, now);
    CHECK(queue.push(Priority::TELEMETRY, c, 20, now));
    CHECK(queue.pull(out, 5, now += 1000) == 5);
    CHECK(queue.push(Priority::FORWARD, b, 20, now) && queue.push(Priority::REPLY, a, 20, now));
    // The open unit finishes first. Then replies overtake everything.
    CHECK(queue.pull(out + 5, 55, now += 1000) == 55);
    CHECK(memcmp(out, c, 20) == 0 && memcmp(out + 20, a, 20) == 0 && memcmp(out + 40, b, 20) == 0);
    CHECK(queue.push(Priority::REPLY, a, 20, now) && queue.push(Priority::REPLY, b, 20, now));
    CHECK(!queue.push(Priority::REPLY, c, 20, now));
    CHECK(queue.counters().overflow[0] == 1);
    CHECK(queue.pull(out, 100, now += 1000) == 40 && out[0] == 'a' && out[20] == 'b');
    CHECK(queue.push(Priority::REPLY, a, 20, now));
    CHECK(queue.pull(out, 100, now += 1000001) == 0 && queue.counters().expired[0] == 1);

    // Paced to the line: one second of 11520 bytes/s, apart from the first burst.
    Tx_Queue<8192, 64, 64> paced(11520, 60000000);
    now = 1000000;
    paced.pull(out, 0, now);
    uint8_t unit[100] = {};
    for (int i = 0; i < 74; i++) {
        CHECK(paced.push(Priority::REPLY, unit, sizeof(unit), now));
    }
    size_t sent = 0;
    for (int i = 0; i < 500; i++) {
        sent += paced.pull(out, sizeof(out), now += 1000);
    }
    CHECK(sent <= 5760 + 64 && sent >= 5760);

    // A camera that stops reading costs counters, never memory or motion.
    Rig rig;
    for (int i = 0; i < 200; i++) {
        rig.external(V::large);
    }
    CHECK(rig.link.camera_tx().overflow[1] > 0 && rig.still());
    rig.now_us += 2000000;
    CHECK(rig.drain(true).size == 0 && rig.link.camera_tx().expired[1] > 0);
}

// Sends one frame and reports everything it caused.
struct Effect {
    bool motion;
    uint8_t camera[200];
    size_t camera_size;
    uint8_t external[200];
    size_t external_size;
};

static Effect effect_of(Rig &rig, const uint8_t *data, size_t size, bool camera)
{
    Effect effect{};
    rig.now_us += 10000;
    camera ? rig.camera(data, size) : rig.external(data, size);
    effect.motion = !rig.still();
    rig.now_us += 10000;
    effect.camera_size = rig.link.pull_camera(effect.camera, sizeof(effect.camera), rig.now_us);
    effect.external_size = rig.link.pull_external(effect.external, sizeof(effect.external), rig.now_us);
    return effect;
}

static bool listed(uint8_t value, const uint8_t *list, size_t size) { return memchr(list, value, size) != nullptr; }

static void readdress(uint8_t *frame, size_t total, unsigned source, unsigned group)
{
    frame[7] = static_cast<uint8_t>(source);
    frame[8] = 0x2e;
    frame[9] = static_cast<uint8_t>(group);
    put_u16(frame + total - 2, crc16_xmodem(frame, total - 2));
}

// The factory loader listens on USB only. Entering it from a serial link would strand the
// gimbal, so no serial request may be obeyed, answered or passed on. Beyond the known
// loader commands this covers every command number, so it does not depend on knowing
// which one the stock application uses.
static void test_no_loader_entry()
{
    // Frames in the recovered loader's own format, with the 0.4.12 image size:
    // version, begin, data and finish.
    const uint8_t version[] = {0xaa, 0, 2, 0, 0x55, 0, 0, 0xd0, 0x2e, 0xf0, 0x0a, 0x66};
    const uint8_t begin[] = {0xaa, 0, 2, 4, 0x55, 0, 0, 0xd0, 0x2e, 0xf0, 0x20, 0x28, 0xea, 3, 0, 0x66};
    const uint8_t block[] = {0xaa, 0, 2, 4, 0x55, 0, 0, 0xd0, 0x2e, 0xf0, 0x23, 0, 0, 1, 2, 0x66};
    const uint8_t finish[] = {0xaa, 0, 2, 8, 0x55, 0, 0, 0xd0, 0x2e, 0xf0, 0x26, 0x28, 0xea, 3, 0, 1, 2, 3, 4, 0x66};
    const struct {
        const uint8_t *data;
        size_t size;
    } loader[] = {{version, sizeof(version)}, {begin, sizeof(begin)}, {block, sizeof(block)}, {finish, sizeof(finish)}};
    for (int camera = 0; camera < 2; camera++) {
        for (const auto &frame : loader) {
            Rig rig;
            silence(rig);
            const Effect effect = effect_of(rig, frame.data, frame.size, camera != 0);
            CHECK(!effect.motion && effect.camera_size == 0 && effect.external_size == 0);
            camera ? rig.camera(V::rate_1_0_private) : rig.external(V::rate_1_0_sdk);
            rig.advance(60000);
            CHECK(!rig.still());
        }
    }

    // Every group and command on the camera link, from the camera and from a PC.
    const uint8_t image_size[] = {0x28, 0xea, 3, 0};
    const uint8_t private_motion[] = {0x06, 0x07};
    const uint8_t private_reply[] = {0x0d, 0x15, 0x17};
    unsigned wrong = 0;
    Rig rig;
    silence(rig);
    for (unsigned source : {0x2CU, 0xD0U}) {
        for (unsigned group = 0; group < 256; group++) {
            for (unsigned command = 0; command < 256; command++) {
                for (size_t size : {size_t{0}, size_t{1}, size_t{4}}) {
                    uint8_t frame[32];
                    const uint8_t code = static_cast<uint8_t>(command);
                    const size_t total = build_a8(frame, sizeof(frame), 9, code, code, image_size, size);
                    readdress(frame, total, source, group);
                    const Effect effect = effect_of(rig, frame, total, true);
                    const bool known = source == 0x2C && group == 0x6B;
                    wrong += effect.external_size != 0;
                    wrong += effect.motion && !(known && listed(code, private_motion, 2));
                    wrong += effect.camera_size &&
                             !(known && listed(code, private_reply, 3) && effect.camera[10] == code);
                }
            }
        }
    }
    CHECK(wrong == 0);

    // Every SDK opcode, external and tunnelled. Only camera functions may be passed on.
    const uint8_t sdk_motion[] = {0x07, 0x08, 0x0e};
    const uint8_t sdk_reply[] = {0x01, 0x02, 0x07, 0x08, 0x0c, 0x0d, 0x0e, 0x19};
    const uint8_t sdk_delegated[] = {0x01, 0x04, 0x05, 0x06, 0x0a, 0x0c, 0x0f, 0x10, 0x11,
                                     0x14, 0x16, 0x18, 0x1a, 0x1b, 0x20, 0x21, 0x30};
    for (unsigned opcode = 0; opcode < 256; opcode++) {
        for (size_t size : {size_t{0}, size_t{1}, size_t{4}}) {
            uint8_t sdk[32], tunnel[64];
            const uint8_t code = static_cast<uint8_t>(opcode);
            const size_t total = build_siyi(sdk, sizeof(sdk), 1, 0, code, image_size, size);
            Effect effect = effect_of(rig, sdk, total, false);
            wrong += effect.motion && !listed(code, sdk_motion, sizeof(sdk_motion));
            wrong += effect.external_size && !listed(code, sdk_reply, sizeof(sdk_reply));
            wrong += effect.camera_size &&
                     !(effect.camera[10] == 0x35 && listed(code, sdk_delegated, sizeof(sdk_delegated)));
            const size_t outer = build_a8(tunnel, sizeof(tunnel), 8, code, 0x16, sdk, total);
            readdress(tunnel, outer, 0x2c, 0x6b);
            effect = effect_of(rig, tunnel, outer, true);
            wrong += effect.motion && !listed(code, sdk_motion, sizeof(sdk_motion));
            wrong += effect.external_size != 0;
            wrong += effect.camera_size && !(effect.camera[10] == 0x16 && listed(code, sdk_reply, sizeof(sdk_reply)));
        }
    }
    CHECK(wrong == 0);

    // MAVLink reboot-to-bootloader: refused when addressed here, unanswered when broadcast.
    {
        Quiet vehicle;
        vehicle.ask(V::reboot_loader);
        CHECK(vehicle.drain(false).is(V::out_ack_246_unsupported_0) && vehicle.still());
        CHECK(vehicle.link.counters().forwarded == 1);  // the heartbeat only
    }
    {
        Quiet vehicle;
        vehicle.ask(V::reboot_loader_broadcast);
        CHECK(vehicle.drain(false).none() && vehicle.still());
    }
}

int main()
{
    struct {
        const char *name;
        void (*run)();
    } const cases[] = {
        {"motion vectors", test_motion_vectors}, {"manual examples", test_manual_examples},
        {"replies", test_replies},               {"presets", test_presets},
        {"refused frames", test_refused_frames}, {"damage", test_damage},
        {"timeout", test_timeout},               {"no replay", test_no_replay},
        {"vehicle keep alive", test_vehicle_keep_alive}, {"rates reported", test_rates_reported},
        {"duplicate rules", test_duplicate_rules},
        {"keep alive", test_keep_alive},         {"stale pose", test_stale_pose},
        {"delegation", test_delegation},         {"camera mavlink", test_camera_mavlink},
        {"set attitude", test_set_attitude},     {"device messages", test_device_messages},
        {"telemetry", test_telemetry},           {"queues", test_queues}, {"sequence", test_sequence},
        {"no loader entry", test_no_loader_entry},
    };
    for (const auto &entry : cases) {
        const unsigned before = Protocol_Test::failures;
        entry.run();
        printf("%s %s\n", Protocol_Test::failures == before ? "PASS" : "FAIL", entry.name);
    }
    printf("%u checks, %u failures\n", Protocol_Test::checks, Protocol_Test::failures);
    return Protocol_Test::failures ? 1 : 0;
}
