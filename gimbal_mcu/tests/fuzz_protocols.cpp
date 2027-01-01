// Deterministic fuzz test of every parser: fuzz_protocols SEED ITERATIONS
//
// Damaged, truncated, spliced and random traffic goes into both links. The checks use
// a separate decoder written for this file, with bitwise checksums:
// - each motion request corresponds to a valid, correctly addressed frame in the input;
// - a valid request straight after the damage is always delivered, exactly;
// - everything transmitted is a run of whole valid frames, with fragments together.
#include <initializer_list>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../protocols/link.h"
#include "protocol_vectors.h"

using namespace Gimbal::Protocol;

static uint64_t random_state;
static unsigned long seed_used, iteration;

static uint32_t rnd()
{
    random_state += 0x9E3779B97F4A7C15ULL;  // splitmix64
    uint64_t z = random_state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return static_cast<uint32_t>((z ^ (z >> 31)) >> 16);
}
static uint32_t below(uint32_t limit) { return rnd() % limit; }

#define REQUIRE(condition)                                                                     \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("FAIL seed %lu iteration %lu: %s (line %d)\n", seed_used, iteration, #condition, __LINE__); \
            fflush(stdout);                                                                    \
            abort();                                                                           \
        }                                                                                      \
    } while (0)

// ---- Reference decoder ----

static unsigned ref_crc16(const uint8_t *p, size_t n)
{
    unsigned v = 0;
    for (; n; n--) {
        v ^= static_cast<unsigned>(*p++) << 8;
        for (int i = 0; i < 8; i++) {
            v = (v & 0x8000) ? ((v << 1) ^ 0x1021) & 0xffff : (v << 1) & 0xffff;
        }
    }
    return v;
}
static unsigned ref_crc8(const uint8_t *p, size_t n)
{
    unsigned v = 0;
    for (; n; n--) {
        v ^= *p++;
        for (int i = 0; i < 8; i++) {
            v = (v & 1) ? (v >> 1) ^ 0x8c : v >> 1;
        }
    }
    return v;
}
static unsigned ref_crcx25(const uint8_t *p, size_t n, unsigned extra)
{
    unsigned v = 0xffff;
    for (size_t k = 0; k <= n; k++) {
        v ^= k < n ? p[k] : extra;
        for (int i = 0; i < 8; i++) {
            v = (v & 1) ? (v >> 1) ^ 0x8408 : v >> 1;
        }
    }
    return v;
}
static unsigned le16(const uint8_t *p) { return p[0] + 256U * p[1]; }

static size_t ref_siyi(const uint8_t *p, size_t n)
{
    if (n < 10 || p[0] != 0x55 || p[1] != 0x66) return 0;
    const size_t total = 10 + le16(p + 3);
    return total <= n && total <= 255 && ref_crc16(p, total - 2) == le16(p + total - 2) ? total : 0;
}
static size_t ref_a8(const uint8_t *p, size_t n)
{
    if (n < 13 || p[0] != 0xaa || p[2] != 2 || ref_crc8(p, 4) != p[4]) return 0;
    const size_t total = 13U + p[3];
    return total <= n && ref_crc16(p, total - 2) == le16(p + total - 2) ? total : 0;
}
static size_t ref_mavlink_length(const uint8_t *p, size_t n)
{
    size_t total = 0;
    if (n >= 8 && p[0] == 0xfe) total = 8U + p[1];
    if (n >= 12 && p[0] == 0xfd) total = 12U + p[1] + ((p[2] & 1) ? 13U : 0U);
    return total <= n ? total : 0;
}
static bool ref_sdk_motion(const uint8_t *p, size_t n)
{
    const size_t total = ref_siyi(p, n);
    return total && !(p[2] & 2) &&
           ((p[7] == 7 && total == 12) || (p[7] == 8 && total == 11) || (p[7] == 14 && total == 14));
}
static bool ref_motion(const uint8_t *p, size_t n, bool camera)
{
    if (camera) {
        const size_t total = ref_a8(p, n);
        if (!total || (p[1] != 8 && p[1] != 9) || p[7] != 0x2c || p[8] != 0x2e || p[9] != 0x6b) return false;
        return (p[10] == 6 && total == 15) || (p[10] == 7 && total == 14) ||
               (p[10] == 0x16 && ref_siyi(p + 11, total - 13) == total - 13 && ref_sdk_motion(p + 11, total - 13));
    }
    if (ref_sdk_motion(p, n)) return true;
    const size_t total = ref_mavlink_length(p, n);
    return total && p[0] == 0xfd && p[7] == (284 & 255) && p[8] == 1 && p[9] == 0 &&
           ref_crcx25(p + 1, 9U + p[1], 99) == le16(p + 10 + p[1]);
}

static unsigned long collisions, late;

// Checksums of 16 bits sometimes match by chance. Damage and probe bytes together then
// form a longer frame that is valid by every rule, and no decoder could tell. Report
// whether such a frame starts in the damage and reaches into the probe.
static bool ref_swallowed(const uint8_t *p, size_t damage, size_t n, bool camera)
{
    for (size_t at = 0; at < damage; at++) {
        size_t total = camera ? ref_a8(p + at, n - at) : ref_siyi(p + at, n - at);
        if (!total && !camera) {
            total = ref_mavlink_length(p + at, n - at);
            const bool v2 = p[at] == 0xfd;
            const size_t header = v2 ? 10 : 6;
            uint8_t extra = 0;
            const uint8_t *f = p + at;
            if (total && v2 && (f[2] & ~1)) {
                total = 0;
            } else if (total) {
                // A message this build does not know is valid with any value of its own byte.
                const bool known = mavlink_crc_extra(v2 ? f[7] + 256U * f[8] + 65536U * f[9] : f[5], extra);
                bool valid = false;
                for (unsigned value = 0; value < 256 && !valid; value++) {
                    valid = (!known || value == extra) &&
                            ref_crcx25(f + 1, header - 1 + f[1], value) == le16(f + header + f[1]);
                }
                total = valid ? total : 0;
            }
        }
        if (at + total > damage) {
            return true;
        }
    }
    return false;
}

// A private motion frame numbered up to 1024 before one already seen is late and refused.
static bool ref_late(const uint8_t *p, size_t damage, size_t n, unsigned sequence)
{
    for (size_t at = 0; at < damage; at++) {
        const size_t total = ref_a8(p + at, n - at);
        const unsigned ahead = total ? (le16(p + at + 5) - sequence) & 0xffff : 0;
        if (ahead && ahead < 1024 && (p[at + 10] == 6 || p[at + 10] == 7 || p[at + 10] == 0x16)) {
            return true;
        }
    }
    return false;
}

// ---- Traffic ----

struct Buffer {
    uint8_t data[4096];
    size_t size;
    void add(const uint8_t *p, size_t n)
    {
        if (size + n <= sizeof(data)) {
            memcpy(data + size, p, n);
            size += n;
        }
    }
};

struct Sample {
    const uint8_t *data;
    size_t size;
};
#define S(name) {Vectors::name, sizeof(Vectors::name)}
static const Sample camera_samples[] = {
    S(private_14), S(private_15), S(private_17), S(private_0d_10hz), S(pose_request_private), S(preset_1_private),
    S(preset_2_private), S(stop_private), S(angle_1_1_private), S(rate_1_0_private), S(bad_destination),
    S(answer_private), S(camera_small_private), S(large_private_1), S(large_private_2), S(loop_private),
    S(impostor_private), S(bad_flags)};
static const Sample external_samples[] = {
    S(pose_request_sdk), S(preset_1_sdk), S(stop_sdk), S(angle_1_1_sdk), S(rate_1_0_sdk), S(record_sdk),
    S(query_0a_sdk), S(fc_heartbeat), S(fc_heartbeat_v1), S(sa_vehicle), S(sa_rates), S(sa_retract_garbage),
    S(sa_bad_partial), S(request_info), S(request_info_v1), S(request_status), S(interval_status_20hz), S(large),
    S(hidden_motion), S(sdk_set_mode), S(gcs_heartbeat)};

// Random contents behind valid checksums reach the code after the parsers.
static size_t forge(uint8_t *out, bool camera)
{
    static const uint8_t opcodes[] = {1, 2, 4, 5, 7, 8, 0x0a, 0x0c, 0x0d, 0x0e, 0x0f, 0x19, 0x22, 0x25, 0x3e};
    uint8_t sdk[300];
    const size_t n = below(8) ? below(6) : below(240);
    const uint8_t head[] = {0x55, 0x66, static_cast<uint8_t>(below(4)), static_cast<uint8_t>(n), 0,
                            static_cast<uint8_t>(rnd()), static_cast<uint8_t>(rnd()),
                            below(5) ? opcodes[below(sizeof(opcodes))] : static_cast<uint8_t>(rnd())};
    memcpy(sdk, head, 8);
    for (size_t i = 0; i < n; i++) sdk[8 + i] = static_cast<uint8_t>(below(3) ? rnd() : below(6));
    const unsigned crc = ref_crc16(sdk, 8 + n);
    sdk[8 + n] = static_cast<uint8_t>(crc);
    sdk[9 + n] = static_cast<uint8_t>(crc >> 8);
    if (!camera) {
        if (below(2)) {  // MAVLink 2 with a random payload for the gimbal messages
            static const unsigned ids[][2] = {{0, 50}, {75, 158}, {76, 152}, {284, 99}};
            const unsigned *id = ids[below(4)];
            const size_t size = 1 + below(40);
            const uint8_t header[] = {0xfd, static_cast<uint8_t>(size), 0, 0, 1, 1, 1,
                                      static_cast<uint8_t>(id[0]), static_cast<uint8_t>(id[0] >> 8), 0};
            memcpy(out, header, 10);
            for (size_t i = 0; i < size; i++) {
                out[10 + i] = static_cast<uint8_t>(below(4) == 0 ? 0 : below(4) == 0 ? 0xff : rnd());
            }
            if (size > 31 && below(2)) {
                out[40] = 1;
                out[41] = 154;
            }
            const unsigned check = ref_crcx25(out + 1, 9 + size, id[1]);
            out[10 + size] = static_cast<uint8_t>(check);
            out[11 + size] = static_cast<uint8_t>(check >> 8);
            return 12 + size;
        }
        memcpy(out, sdk, 10 + n);
        return 10 + n;
    }
    if (below(5) == 0) {  // settings, half with a real name and mostly the right length
        uint8_t payload[24];
        for (uint8_t &byte : payload) byte = static_cast<uint8_t>(below(3) ? 0 : rnd());
        const bool write = below(2);
        if (below(2)) memcpy(payload + (write ? 4 : 1), below(2) ? "first\0\0\0\0\0\0\0\0\0\0" : "second\0\0\0\0\0\0\0\0\0", 16);
        if (!write && below(2)) payload[0] = 255;
        const size_t length = below(8) ? (write ? 24 : 17) : below(25);
        const uint8_t head_bytes[] = {0xaa, static_cast<uint8_t>(below(8) ? 9 : 8), 2, static_cast<uint8_t>(length), 0,
                                      1, 2, 0x2c, 0x2e, 0x6b, static_cast<uint8_t>(write ? 0x62 : 0x61)};
        memcpy(out, head_bytes, 11);
        out[4] = static_cast<uint8_t>(ref_crc8(out, 4));
        memcpy(out + 11, payload, length);
        const unsigned sum = ref_crc16(out, 11 + length);
        out[11 + length] = static_cast<uint8_t>(sum);
        out[12 + length] = static_cast<uint8_t>(sum >> 8);
        return 13 + length;
    }
    static const uint8_t commands[] = {6, 7, 0x0d, 0x15, 0x16, 0x16, 0x16, 0x17, 0x35, 0x35, 0x63};
    const uint8_t command = below(6) ? commands[below(sizeof(commands))] : static_cast<uint8_t>(rnd());
    const bool whole = command == 0x16 || command == 0x35;
    const size_t size = whole ? 10 + n : below(4);
    out[0] = 0xaa;
    out[1] = static_cast<uint8_t>(8 + below(3));
    out[2] = 2;
    out[3] = static_cast<uint8_t>(size);
    out[4] = static_cast<uint8_t>(ref_crc8(out, 4));
    out[5] = static_cast<uint8_t>(rnd());
    out[6] = static_cast<uint8_t>(rnd());
    out[7] = 0x2c;
    out[8] = 0x2e;
    out[9] = 0x6b;
    out[10] = command;
    memcpy(out + 11, whole ? sdk : sdk + 8, size);
    const unsigned check = ref_crc16(out, 11 + size);
    out[11 + size] = static_cast<uint8_t>(check);
    out[12 + size] = static_cast<uint8_t>(check >> 8);
    return 13 + size;
}

static void piece(Buffer &out, bool camera)
{
    uint8_t data[600];
    size_t size = 0;
    const uint32_t kind = below(10);
    if (kind == 0) {  // noise, rich in start bytes
        static const uint8_t starts[] = {0xaa, 0x55, 0x66, 0xfd, 0xfe, 0x02, 0x00, 0xff};
        size = below(300);
        for (size_t i = 0; i < size; i++) {
            data[i] = below(3) ? static_cast<uint8_t>(rnd()) : starts[below(sizeof(starts))];
        }
    } else if (kind < 5) {
        size = forge(data, camera);
    } else {
        const Sample &sample = camera ? camera_samples[below(sizeof(camera_samples) / sizeof(Sample))]
                                      : external_samples[below(sizeof(external_samples) / sizeof(Sample))];
        size = sample.size;
        memcpy(data, sample.data, size);
    }
    switch (size ? below(6) : 0) {
    case 1:
        for (uint32_t flips = 1 + below(4); flips; flips--) data[below(static_cast<uint32_t>(size))] ^= static_cast<uint8_t>(1U << below(8));
        break;
    case 2: size = below(static_cast<uint32_t>(size)); break;
    case 3: {  // lose bytes from the middle
        const size_t at = below(static_cast<uint32_t>(size));
        const size_t lost = 1 + below(static_cast<uint32_t>(size - at));
        memmove(data + at, data + at + lost, size - at - lost);
        size -= lost;
        break;
    }
    default: break;
    }
    out.add(data, size);
}

// ---- Checks on output ----

static void check_camera_output(const Buffer &out)
{
    uint8_t stream[8192];
    size_t used = 0;
    bool open = false;
    for (size_t at = 0; at < out.size;) {
        const size_t size = ref_a8(out.data + at, out.size - at);
        REQUIRE(size != 0);
        REQUIRE(out.data[at + 7] == 0x2e && out.data[at + 8] == 0x2c);
        const bool fragment = out.data[at + 10] == 0x3f;
        REQUIRE(!open || fragment);  // nothing between fragments
        if (fragment) {
            memcpy(stream + used, out.data + at + 11, size - 13);
            used += size - 13;
            const size_t message = ref_mavlink_length(stream, used);
            REQUIRE(message == 0 || message == used);
            open = message == 0;
            used = open ? used : 0;
        }
        at += size;
    }
    REQUIRE(!open);
}

static void check_external_output(const Buffer &out)
{
    for (size_t at = 0; at < out.size;) {
        size_t size = ref_siyi(out.data + at, out.size - at);
        if (size) {
            REQUIRE(out.data[at + 2] & 2);  // only replies leave here
        } else {
            size = ref_mavlink_length(out.data + at, out.size - at);
        }
        REQUIRE(size != 0);
        at += size;
    }
}

static void check_command(const Motion_Command &command, const Buffer &in, bool camera, uint64_t now_us)
{
    REQUIRE((command.source == Link_Source::CAMERA) == camera);
    REQUIRE(command.receipt_us <= now_us && command.expiry_us > now_us);
    REQUIRE(command.expiry_us - command.receipt_us <= 5000000);
    for (int i = 0; i < 3; i++) {
        REQUIRE(isfinite(command.angle_rad[i]) && isfinite(command.rate_rads[i]));
        REQUIRE(fabsf(command.angle_rad[i]) < 3.15f);
    }
    REQUIRE(command.axes <= 7 && (command.earth_axes & ~command.axes) == 0);
    if (command.motion == Motion::KEEP_ALIVE) return;
    REQUIRE(command.axes != 0);
    bool found = false;
    for (size_t at = 0; at < in.size && !found; at++) {
        found = ref_motion(in.data + at, in.size - at, camera);
    }
    REQUIRE(found);
}

static void fuzz_buffers()
{
    // Exact allocations let the address sanitizer see any read past the end.
    const size_t size = 1 + below(300);
    uint8_t *data = static_cast<uint8_t *>(malloc(size));
    for (size_t i = 0; i < size; i++) data[i] = static_cast<uint8_t>(rnd());
    static const uint8_t starts[] = {0xaa, 0x55, 0xfd, 0xfe};
    data[0] = starts[below(4)];
    if (size > 4 && below(2)) {
        data[1] = data[0] == 0x55 ? 0x66 : data[1];
        data[2] = data[0] == 0xfd ? static_cast<uint8_t>(below(2)) : 2;
        if (data[0] == 0xaa) data[4] = static_cast<uint8_t>(ref_crc8(data, 4));
    }
    for (Scan (*scan)(const uint8_t *, size_t) : {scan_a8, scan_siyi, scan_external, scan_camera_stream}) {
        const Scan result = scan(data, size);
        REQUIRE(result.result != Scan::Result::MORE || result.size > size);
        REQUIRE(result.result != Scan::Result::COMPLETE || (result.size && result.size <= size));
    }
    free(data);

    uint8_t payload[SET_ATTITUDE_SIZE];
    for (uint8_t &byte : payload) byte = static_cast<uint8_t>(rnd());
    for (int i = 0; i < 7; i++) {
        const float values[] = {NAN, INFINITY, 0.0f, 0.5f, -0.5f, 1.0f};
        const uint32_t pick = below(7);
        if (pick < 6) memcpy(payload + 4 * i, &values[pick], 4);
    }
    Motion_Command command{};
    if (decode_set_attitude(payload, command)) {
        for (int i = 0; i < 3; i++) {
            REQUIRE(isfinite(command.angle_rad[i]) && isfinite(command.rate_rads[i]));
        }
        REQUIRE(command.axes);
    }
}

// Every write must come from a valid 6B/62 request that names the setting.
static unsigned long long settings_written;
struct Settings : Settings_Port {
    const Buffer *input = nullptr;
    uint8_t count() const override { return 2; }
    bool read(uint8_t index, apcam_gmcu_param &out) const override
    {
        if (index > 1) return false;
        out = apcam_gmcu_param{};
        out.index = index;
        strcpy(out.name, index ? "second" : "first");
        return true;
    }
    apcam_gmcu_result write(uint8_t index, float value) override
    {
        REQUIRE(index < 2 && input);
        bool found = false;
        for (size_t at = 0; at < input->size && !found; at++) {
            const uint8_t *p = input->data + at;
            const size_t total = ref_a8(p, input->size - at);
            found = total == 37 && p[1] == 9 && p[7] == 0x2c && p[8] == 0x2e && p[9] == 0x6b && p[10] == 0x62 &&
                    !strncmp(reinterpret_cast<const char *>(p + 15), index ? "second" : "first", 16) &&
                    !memcmp(p + 31, &value, 4);
        }
        REQUIRE(found);
        settings_written++;
        return APCAM_GMCU_STORED;
    }
    bool failed() const override { return false; }
};

struct World {
    Settings settings{};
    Link link{Config{}, &settings};
    Status status{};
    uint64_t now_us = 1000000;
    Buffer to_camera{}, to_external{};

    void tick(uint32_t us)
    {
        now_us += us;
        status.pose_us = now_us;
        link.update(now_us, status);
    }
    void pull(uint32_t limit)
    {
        uint8_t part[200];
        to_camera.add(part, link.pull_camera(part, below(limit), now_us));
        to_external.add(part, link.pull_external(part, below(limit), now_us));
    }
};

static void fuzz_link(World &world, uint16_t serial)
{
    const bool camera = below(2);
    Buffer in{};
    Motion_Command command{};
    for (uint32_t pieces = 1 + below(6); pieces; pieces--) piece(in, camera);
    world.settings.input = camera ? &in : nullptr;

    const auto feed = [&](const uint8_t *data, size_t size) {
        for (size_t i = 0; i < size; i++) {
            camera ? world.link.receive_camera(data[i], world.now_us) : world.link.receive_external(data[i], world.now_us);
            if (below(64) == 0) {
                world.tick(below(20) ? below(200) : below(70000));
                world.pull(200);
            }
            while (below(8) == 0 && world.link.take_command(world.now_us, command)) {
                check_command(command, in, camera, world.now_us);
            }
        }
    };
    feed(in.data, in.size);

    // The probe follows with no pause: SDK 0E with a yaw unique to this round.
    const int16_t yaw = static_cast<int16_t>(serial % 1300);
    uint8_t probe[40] = {0x55, 0x66, 1, 4, 0, static_cast<uint8_t>(serial), static_cast<uint8_t>(serial >> 8), 0x0e,
                         static_cast<uint8_t>(yaw), static_cast<uint8_t>(yaw >> 8), 0x9c, 0xff};
    size_t size = 14;
    unsigned crc = ref_crc16(probe, 12);
    probe[12] = static_cast<uint8_t>(crc);
    probe[13] = static_cast<uint8_t>(crc >> 8);
    if (camera) {
        memmove(probe + 11, probe, size);
        const uint8_t head[] = {0xaa, 8, 2, 14, 0, static_cast<uint8_t>(serial), static_cast<uint8_t>(serial >> 8),
                                0x2c, 0x2e, 0x6b, 0x16};
        memcpy(probe, head, 11);
        probe[4] = static_cast<uint8_t>(ref_crc8(probe, 4));
        crc = ref_crc16(probe, 25);
        probe[25] = static_cast<uint8_t>(crc);
        probe[26] = static_cast<uint8_t>(crc >> 8);
        size = 27;
    }
    // Before it is sent: a damaged settings write may end inside it by a checksum collision.
    const size_t damage = in.size;
    in.add(probe, size);
    for (size_t i = 0; i < size; i++) {
        camera ? world.link.receive_camera(probe[i], world.now_us) : world.link.receive_external(probe[i], world.now_us);
    }
    for (int i = 0; i < 60; i++) {
        world.tick(5000);
        world.pull(200);
    }
    bool delivered = false;
    while (world.link.take_command(world.now_us, command)) {
        check_command(command, in, camera, world.now_us);
        delivered = delivered || (command.motion == Motion::ANGLE && command.axes == POINTING_AXES &&
                                  fabs(command.angle_rad[YAW_AXIS] + yaw * M_PI / 1800) < 1e-4 &&
                                  fabs(command.angle_rad[PITCH_AXIS] + 10 * M_PI / 180) < 1e-4);
    }
    if (!delivered) {
        if (camera && ref_late(in.data, damage, in.size, serial)) {
            late++;
        } else {
            REQUIRE(ref_swallowed(in.data, damage, in.size, camera));
            collisions++;
        }
    }

    // Let both lines run dry, then judge all that was sent.
    for (int quiet = 0; quiet < 30;) {
        uint8_t part[200];
        world.now_us += 5000;
        const size_t a = world.link.pull_camera(part, sizeof(part), world.now_us);
        world.to_camera.add(part, a);
        const size_t b = world.link.pull_external(part, sizeof(part), world.now_us);
        world.to_external.add(part, b);
        quiet = a + b ? 0 : quiet + 1;
    }
    if (world.to_camera.size < sizeof(world.to_camera.data) - 200) check_camera_output(world.to_camera);
    if (world.to_external.size < sizeof(world.to_external.data) - 200) check_external_output(world.to_external);
    world.to_camera.size = world.to_external.size = 0;
    world.now_us += 1000000;  // numbers of this round say nothing about the next
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    seed_used = strtoul(argv[1], nullptr, 0);
    const unsigned long iterations = strtoul(argv[2], nullptr, 0);
    random_state = seed_used * 0x2545F4914F6CDD1DULL;
    World *world = nullptr;
    unsigned long long bytes = 0;
    for (iteration = 0; iteration < iterations; iteration++) {
        if (iteration % 500 == 0) {
            if (world) bytes += world->link.camera_rx().frames + world->link.external_rx().frames;
            delete world;
            world = new World;
            world->status.pose_valid = true;
            world->status.mounting = Mounting::UPRIGHT;
            world->tick(1);
        }
        fuzz_link(*world, static_cast<uint16_t>(iteration + 1));
        fuzz_buffers();
    }
    delete world;
    printf("PASS fuzz seed %lu: %lu rounds, %llu valid frames among the damage, %llu settings written, "
           "%lu checksum collisions, %lu late\n", seed_used, iterations, bytes, settings_written, collisions, late);
    // Far more than chance allows would mean that valid frames are being lost.
    return collisions > 5 + iterations / 2000;
}
