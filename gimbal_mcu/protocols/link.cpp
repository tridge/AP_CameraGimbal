#include "link.h"

#include <string.h>

#include "a8_units.h"

namespace Gimbal {
namespace Protocol {
namespace {

// Outer flags of the private link.
constexpr uint8_t FLAG_PLAIN = 0x08;
constexpr uint8_t FLAG_REQUEST = 0x09;
constexpr uint8_t FLAG_REPLY = 0x0A;

// Commands on private link 6B.
constexpr uint8_t A8_RATE = 0x06;
constexpr uint8_t A8_PRESET = 0x07;
constexpr uint8_t A8_TELEMETRY = 0x0D;
constexpr uint8_t A8_STARTUP_14 = 0x14;
constexpr uint8_t A8_MODE = 0x15;
constexpr uint8_t A8_TUNNEL = 0x16;
constexpr uint8_t A8_MOUNTING = 0x17;
constexpr uint8_t A8_DELEGATE = 0x35;
constexpr uint8_t A8_EXTERNAL = 0x3F;
constexpr uint8_t A8_POSE = 0x50;

// SIYI SDK opcodes answered here.
constexpr uint8_t SDK_VERSION = 0x01;
constexpr uint8_t SDK_HARDWARE = 0x02;
constexpr uint8_t SDK_RATE = 0x07;
constexpr uint8_t SDK_CENTER = 0x08;
constexpr uint8_t SDK_FUNCTION = 0x0C;
constexpr uint8_t SDK_POSE = 0x0D;
constexpr uint8_t SDK_ANGLE = 0x0E;
constexpr uint8_t SDK_MODE = 0x19;

constexpr uint8_t SDK_STREAM = 0x25;
constexpr uint8_t SDK_VEHICLE_ATTITUDE = 0x22;
constexpr uint8_t AUTOPILOT_COMPONENT = 1;
constexpr int REORDER_FRAMES = 1024;  // more than the camera link carries in REPEAT_WINDOW_US
constexpr uint64_t ATTITUDE_SWITCH_US = 250000;

constexpr uint8_t SDK_IS_REPLY = 0x02;

constexpr uint32_t REPEAT_WINDOW_US = 1000000;
constexpr uint32_t ALIVE_INTERVAL_US = 100000;
constexpr uint32_t HEARTBEAT_INTERVAL_US = 1000000;
constexpr uint32_t LINK_STATUS_INTERVAL_US = 200000;
constexpr uint32_t STATUS_INTERVAL_DEFAULT_US = 100000;
constexpr uint32_t STATUS_INTERVAL_MIN_US = 20000;
constexpr uint32_t AUTOPILOT_LOST_US = 5000000;
constexpr uint8_t POSE_HZ_MAX = 50;

constexpr uint16_t MAV_CMD_SET_MESSAGE_INTERVAL = 511;
constexpr uint16_t MAV_CMD_REQUEST_MESSAGE = 512;

constexpr uint8_t index(Link_Source source)
{
    return static_cast<uint8_t>(source);
}

constexpr uint64_t since(uint64_t now_us, uint64_t then_us)
{
    return now_us >= then_us ? now_us - then_us : UINT64_MAX;
}

// Camera functions that Linux implements. Everything else is refused here, because an
// opcode that both sides pass on could circulate for ever.
bool camera_opcode(uint8_t opcode)
{
    switch (opcode) {
    case 0x04:  // focus, zoom
    case 0x05:
    case 0x06:
    case 0x0A:  // configuration
    case SDK_FUNCTION:
    case 0x0F:  // absolute zoom
    case 0x10:  // stream layout
    case 0x11:
    case 0x14:  // thermal
    case 0x16:  // zoom range and current zoom
    case 0x18:
    case 0x1A:
    case 0x1B:
    case 0x20:  // codec settings
    case 0x21:
    case 0x30:  // clock
        return true;
    default:
        return false;
    }
}

bool stop_rates(const uint8_t *payload, size_t size)
{
    return size == 2 && payload[0] == 0 && payload[1] == 0;
}

constexpr uint8_t MODE_UNCHANGED = 255;

bool private_stop(uint8_t command, const uint8_t *payload, size_t size)
{
    return (command == A8_RATE && stop_rates(payload, size)) ||
           (command == A8_TUNNEL && size >= SIYI_OVERHEAD && payload[7] == SDK_RATE &&
            stop_rates(payload + SIYI_HEADER_SIZE, size - SIYI_OVERHEAD));
}

// Whether a private frame asks for motion other than a stop. The tunnelled packet has
// not been validated yet.
bool private_motion(uint8_t command, const uint8_t *payload, size_t size)
{
    if (command == A8_TUNNEL && size >= SIYI_OVERHEAD) {
        const uint8_t opcode = payload[7];
        return opcode == SDK_CENTER || opcode == SDK_ANGLE ||
               (opcode == SDK_RATE && !stop_rates(payload + SIYI_HEADER_SIZE, size - SIYI_OVERHEAD));
    }
    return command == A8_PRESET || (command == A8_RATE && !stop_rates(payload, size));
}

}  // namespace

Link::Link(const Config &config, Settings_Port *settings)
    : config_(config),
      settings_(settings),
      camera_scanner_(config.camera_gap_us),
      external_scanner_(config.external_gap_us),
      camera_stream_(config.reassembly_us),
      camera_tx_(config.camera_bytes_per_s, config.tx_max_age_us),
      external_tx_(config.external_bytes_per_s, config.tx_max_age_us),
      vehicle_id_(config.system_id),
      system_id_(config.system_id)
{
}

void Link::receive_camera(uint8_t byte, uint64_t now_us)
{
    camera_scanner_.push(byte, now_us, [this](const Frame &frame) { camera_frame(frame); });
}

void Link::receive_external(uint8_t byte, uint64_t now_us)
{
    external_scanner_.push(byte, now_us, [this](const Frame &frame) { external_frame(frame); });
}

size_t Link::pull_camera(uint8_t *out, size_t capacity, uint64_t now_us)
{
    return camera_tx_.pull(out, capacity, now_us);
}

size_t Link::pull_external(uint8_t *out, size_t capacity, uint64_t now_us)
{
    return external_tx_.pull(out, capacity, now_us);
}

void Link::update(uint64_t now_us, const Status &status)
{
    status_ = status;
    camera_scanner_.poll(now_us, [this](const Frame &frame) { camera_frame(frame); });
    external_scanner_.poll(now_us, [this](const Frame &frame) { external_frame(frame); });
    camera_stream_.poll(now_us, [this](const Frame &frame) { camera_stream_frame(frame); });

    if (!link_status_started_ || since(now_us, link_status_us_) >= LINK_STATUS_INTERVAL_US) {
        link_status_started_ = true;
        link_status_us_ = now_us;
        send_status(now_us);
    }
    answer_disarm(now_us);
    adopt_heard(now_us);
    uint8_t pose[6];
    if (pose_interval_us_ && since(now_us, pose_sent_us_) >= pose_interval_us_ && pose_fresh(now_us) &&
        private_pose(status_, pose)) {
        pose_sent_us_ = now_us;
        send_private(Priority::TELEMETRY, FLAG_REPLY, A8_POSE, pose, sizeof(pose), now_us);
    }
    if (system_id_ == 0) {
        return;
    }
    if (!heartbeat_started_ || since(now_us, heartbeat_us_) >= HEARTBEAT_INTERVAL_US) {
        // Keep the average at 1 Hz unless a whole beat was missed.
        const bool late = !heartbeat_started_ || since(now_us, heartbeat_us_) >= 2 * HEARTBEAT_INTERVAL_US;
        heartbeat_us_ = late ? now_us : heartbeat_us_ + HEARTBEAT_INTERVAL_US;
        heartbeat_started_ = true;
        uint8_t heartbeat[HEARTBEAT_SIZE];
        encode_heartbeat(heartbeat, status_);
        // The vehicle drops a gimbal without heartbeats, so they do not yield.
        send_mavlink(Priority::REPLY, Mavlink_Id::HEARTBEAT, heartbeat, sizeof(heartbeat), now_us);
    }
    if (status_interval_us_ && since(now_us, status_sent_us_) >= status_interval_us_ && pose_fresh(now_us)) {
        status_sent_us_ = now_us;
        send_attitude_status(Priority::TELEMETRY, now_us);
    }
}

bool Link::take_command(uint64_t now_us, Motion_Command &command)
{
    for (;;) {
        uint8_t chosen = LINK_SOURCE_COUNT;
        for (uint8_t i = 0; i < LINK_SOURCE_COUNT; i++) {
            if (has_pending_[i] &&
                (chosen == LINK_SOURCE_COUNT || pending_[i].receipt_us < pending_[chosen].receipt_us)) {
                chosen = i;
            }
        }
        if (chosen == LINK_SOURCE_COUNT) {
            return false;
        }
        has_pending_[chosen] = false;
        if (now_us >= pending_[chosen].receipt_us && now_us < pending_[chosen].expiry_us) {
            command = pending_[chosen];
            return true;
        }
        count(counters_.expired);
    }
}

bool Link::take_disarm()
{
    const bool wanted = disarm_wanted_;
    disarm_wanted_ = false;
    return wanted;
}

// ---- Private camera link ----

void Link::camera_frame(const Frame &frame)
{
    const uint8_t flags = frame.data[1];
    const uint8_t command = frame.data[10];
    const uint8_t *payload = frame.data + A8_HEADER_SIZE;
    const size_t size = frame.size - A8_OVERHEAD;
    const uint64_t now_us = frame.receipt_us;

    if (frame.data[7] != 0x2C || frame.data[8] != 0x2E || frame.data[9] != 0x6B) {
        count(counters_.misaddressed);
        return;
    }
    if (command == A8_DELEGATE && flags == FLAG_REPLY) {
        alive(Link_Source::CAMERA, now_us);
        for (size_t i = 0; i < size; i++) {
            camera_stream_.push(payload[i], now_us, [this](const Frame &inner) { camera_stream_frame(inner); });
        }
        return;
    }
    if (flags != FLAG_PLAIN && flags != FLAG_REQUEST) {
        count(counters_.malformed);
        return;
    }
    if (command != APCAM_GMCU_HEALTH) {  // sent by itself, so it must not keep a lease alive
        alive(Link_Source::CAMERA, now_us);
    }

    // A second delivery of the same motion frame must not restart it. Stops always pass.
    const uint32_t key = (static_cast<uint32_t>(get_u16(frame.data + 5)) << 16) |
                         get_u16(frame.data + frame.size - 2);
    const bool moves = private_motion(command, payload, size);
    const bool stop = private_stop(command, payload, size);
    if ((moves && repeated(recent_motion_, key, now_us)) ||
        ((moves || stop) && older_motion(get_u16(frame.data + 5), stop, now_us))) {
        count(counters_.duplicates);
        return;
    }

    switch (command) {
    case A8_RATE:
        rate_request(payload, size, Link_Source::CAMERA, now_us);
        return;
    case A8_PRESET:
        preset_request(payload, size, Link_Source::CAMERA, now_us);
        return;
    case A8_TELEMETRY:
        if (size != 1 || payload[0] > POSE_HZ_MAX) {
            count(counters_.malformed);
            return;
        }
        pose_interval_us_ = payload[0] ? 1000000U / payload[0] : 0;
        if (flags == FLAG_REQUEST) {
            send_private(Priority::REPLY, FLAG_REPLY, A8_TELEMETRY, payload, 1, now_us);
        }
        return;
    case A8_MODE:
        if (size > 1) {
            count(counters_.malformed);
            return;
        }
        select_mode(size ? payload[0] : MODE_UNCHANGED, now_us);  // the answer is the mode in use
        return;
    case A8_MOUNTING: {
        if (size != 0) {
            count(counters_.malformed);
            return;
        }
        const uint8_t mounting = static_cast<uint8_t>(status_.mounting);
        send_private(Priority::REPLY, FLAG_REPLY, A8_MOUNTING, &mounting, 1, now_us);
        return;
    }
    case A8_TUNNEL: {
        const Scan inner = size ? scan_siyi(payload, size) : Scan{};
        if (inner.result != Scan::Result::COMPLETE || inner.size != size) {
            count(counters_.malformed);
            return;
        }
        siyi_request(payload, size, Link_Source::CAMERA, now_us);
        return;
    }
    case APCAM_GMCU_PARAM_READ:
    case APCAM_GMCU_PARAM_WRITE:
        if (flags != FLAG_REQUEST) {
            count(counters_.malformed);
        } else if (command == APCAM_GMCU_PARAM_READ) {
            read_setting(payload, size, now_us);
        } else {
            write_setting(payload, size, now_us);
        }
        return;
    case APCAM_GMCU_DISARM:
        if (flags != FLAG_REQUEST) {
            count(counters_.malformed);
        } else {
            disarm_request(payload, size, now_us);
        }
        return;
    case APCAM_GMCU_HEALTH:
        if (flags != FLAG_REQUEST || size != APCAM_GMCU_HEALTH_ANSWER_SIZE) {
            count(counters_.malformed);
        } else if (get_u32(payload) == config_.boot_id) {
            camera_answered_ = true;
        }
        return;
    case A8_STARTUP_14:  // meaning unknown, and the camera does not wait for a reply
    default:
        count(counters_.unsupported);
        return;
    }
}

// ---- Status and settings, apcam/gimbal_mcu_link.h ----

void Link::send_status(uint64_t now_us)
{
    uint8_t out[APCAM_GMCU_STATUS_SIZE]{};
    out[0] = APCAM_GMCU_LAYOUT;
    out[1] = status_.state;
    out[2] = status_.mode;
    out[3] = status_.owner;
    out[4] = status_.health;
    out[5] = settings_ ? settings_->count() : 0;
    out[6] = status_.stop_reason;
    out[7] = static_cast<uint8_t>((control_free(now_us) ? APCAM_GMCU_CONTROL_FREE : 0) | APCAM_GMCU_HAS_DISARM |
                                  (settings_ && settings_->failed() ? APCAM_GMCU_UNSAVED : 0) |
                                  (status_.degraded_axes ? APCAM_GMCU_REDUCED : 0) |
                                  ((status_.refusal & APCAM_GMCU_REFUSAL_MASK) << APCAM_GMCU_REFUSAL_SHIFT));
    put_u32(out + 8, status_.fault_bits);
    put_u32(out + 12, config_.boot_id);
    put_u32(out + 16, static_cast<uint32_t>(now_us / 1000));
    for (size_t i = 0; i < APCAM_GMCU_VERSION && config_.build_id[i]; i++) {
        out[20 + i] = static_cast<uint8_t>(config_.build_id[i]);
    }
    send_private(Priority::TELEMETRY, FLAG_PLAIN, APCAM_GMCU_STATUS, out, sizeof(out), now_us);
    send_health(now_us);
}

void Link::send_health(uint64_t now_us)
{
    uint8_t out[APCAM_GMCU_HEALTH_SIZE]{};
    out[0] = APCAM_GMCU_LAYOUT;
    memcpy(out + 1, status_.link_health, APCAM_GMCU_LINKS);
    out[1 + APCAM_GMCU_LINKS] = status_.uncalibrated_axes;
    out[2 + APCAM_GMCU_LINKS] = static_cast<uint8_t>((status_.horizon_degraded ? APCAM_GMCU_HORIZON_DEGRADED : 0) |
                                                       (status_.motors_latched ? APCAM_GMCU_MOTORS_LATCHED : 0));
    put_u32(out + 3 + APCAM_GMCU_LINKS, config_.boot_id);
    send_private(Priority::TELEMETRY, FLAG_PLAIN, APCAM_GMCU_HEALTH, out, sizeof(out), now_us);
}

// Compares all 16 bytes, so an unpadded name matches nothing.
bool Link::find_setting(const uint8_t name[APCAM_GMCU_NAME], apcam_gmcu_param &param) const
{
    const uint8_t count = settings_ ? settings_->count() : 0;
    for (uint8_t i = 0; i < count; i++) {
        if (settings_->read(i, param) && memcmp(param.name, name, APCAM_GMCU_NAME) == 0) {
            return true;
        }
    }
    return false;
}

void Link::read_setting(const uint8_t *payload, size_t size, uint64_t now_us)
{
    if (size != APCAM_GMCU_READ_SIZE) {
        count(counters_.malformed);
        return;
    }
    apcam_gmcu_param param{};
    const bool found = payload[0] == APCAM_GMCU_BY_NAME ? find_setting(payload + 1, param)
                                                       : settings_ && settings_->read(payload[0], param);
    uint8_t out[APCAM_GMCU_READ_REPLY_SIZE]{};
    out[0] = payload[0];
    if (found) {
        memcpy(out + 1, param.name, APCAM_GMCU_NAME);
        out[17] = param.type;
        out[18] = param.writable;
        put_float(out + 19, param.value);
        put_float(out + 23, param.minimum);
        put_float(out + 27, param.maximum);
        put_float(out + 31, param.default_value);
        memcpy(out + 35, param.unit, APCAM_GMCU_UNIT);
    } else {
        memcpy(out + 1, payload + 1, APCAM_GMCU_NAME);
        out[17] = 255;
    }
    send_private(Priority::REPLY, FLAG_REPLY, APCAM_GMCU_PARAM_READ, out, sizeof(out), now_us);
}

void Link::write_setting(const uint8_t *payload, size_t size, uint64_t now_us)
{
    if (size != APCAM_GMCU_WRITE_SIZE) {
        count(counters_.malformed);
        return;
    }
    // Number, name and value. The value last stored ends the reply.
    if (has_write_reply_ && memcmp(write_reply_, payload, 20) == 0 && memcmp(write_reply_ + 21, payload + 20, 4) == 0) {
        count(counters_.duplicates);  // already stored: only the reply is repeated
    } else {
        apcam_gmcu_param param{};
        apcam_gmcu_result result = APCAM_GMCU_UNKNOWN;
        if (find_setting(payload + 4, param)) {
            result = settings_->write(param.index, get_float(payload + 20));
            settings_->read(param.index, param);
        }
        memcpy(write_reply_, payload, 20);
        write_reply_[20] = result;
        put_float(write_reply_ + 21, param.value);
        has_write_reply_ = result == APCAM_GMCU_STORED;
    }
    send_private(Priority::REPLY, FLAG_REPLY, APCAM_GMCU_PARAM_WRITE, write_reply_, sizeof(write_reply_), now_us);
}

void Link::disarm_request(const uint8_t *payload, size_t size, uint64_t now_us)
{
    if (size != APCAM_GMCU_DISARM_SIZE) {
        count(counters_.malformed);
        return;
    }
    if (get_u32(payload + 4) != config_.boot_id) {
        uint8_t out[APCAM_GMCU_DISARM_REPLY_SIZE];
        memcpy(out, payload, 4);
        put_u32(out + 4, config_.boot_id);
        out[8] = 1;
        send_private(Priority::REPLY, FLAG_REPLY, APCAM_GMCU_DISARM, out, sizeof(out), now_us);
        return;
    }
    disarm_request_ = get_u32(payload);
    disarm_wanted_ = disarm_unanswered_ = true;
    for (bool &pending : has_pending_) {
        pending = false;
    }
}

void Link::answer_disarm(uint64_t now_us)
{
    if (!disarm_unanswered_ || disarm_wanted_ || status_.state == APCAM_GMCU_ACTIVE) {
        return;
    }
    disarm_unanswered_ = false;
    uint8_t out[APCAM_GMCU_DISARM_REPLY_SIZE]{};
    put_u32(out, disarm_request_);
    put_u32(out + 4, config_.boot_id);
    send_private(Priority::REPLY, FLAG_REPLY, APCAM_GMCU_DISARM, out, sizeof(out), now_us);
}

// Whole packets from the camera, on their way to the external connector.
void Link::camera_stream_frame(const Frame &frame)
{
    if (frame.kind == Frame::Kind::SIYI && frame.data[7] == SDK_VERSION) {
        // Only the camera knows its version. SDK_VERSION below makes the whole reply.
        if ((frame.data[2] & SDK_IS_REPLY) && frame.size >= SIYI_OVERHEAD + sizeof(camera_version_)) {
            memcpy(camera_version_, frame.data + SIYI_HEADER_SIZE, sizeof(camera_version_));
        } else {
            count(counters_.malformed);
        }
        return;
    }
    // Neither requests nor a second gimbal identity may leave through this path.
    const bool allowed = frame.kind == Frame::Kind::SIYI
                             ? (frame.data[2] & SDK_IS_REPLY) != 0
                             : view_mavlink(frame.data).component != config_.component_id;
    if (!allowed) {
        count(counters_.malformed);
        return;
    }
    const Priority priority = frame.kind == Frame::Kind::SIYI ? Priority::REPLY : Priority::FORWARD;
    if (external_tx_.push(priority, frame.data, frame.size, frame.receipt_us)) {
        count(counters_.returned);
    }
}

void Link::send_private(Priority priority, uint8_t flags, uint8_t command, const uint8_t *payload,
                        size_t size, uint64_t now_us)
{
    uint8_t unit[MAVLINK_FRAME_MAX + 2 * A8_OVERHEAD];
    size_t used = 0;
    do {  // fragments travel as one unit, so nothing can come between them
        const size_t part = size < A8_PAYLOAD_MAX ? size : A8_PAYLOAD_MAX;
        const size_t built =
            build_a8(unit + used, sizeof(unit) - used, flags, private_sequence_++, command, payload, part);
        if (built == 0) {
            return;
        }
        used += built;
        payload += part;
        size -= part;
    } while (size);
    camera_tx_.push(priority, unit, used, now_us);
}

// ---- SIYI SDK, external or tunnelled ----

void Link::external_frame(const Frame &frame)
{
    if (frame.kind == Frame::Kind::SIYI) {
        siyi_request(frame.data, frame.size, Link_Source::VEHICLE, frame.receipt_us);
    } else if (frame.kind == Frame::Kind::UNKNOWN_MAVLINK) {
        count(counters_.unsupported);
    } else {
        mavlink_frame(frame);
    }
}

void Link::siyi_request(const uint8_t *data, size_t size, Link_Source source, uint64_t now_us)
{
    if (data[2] & SDK_IS_REPLY) {
        count(counters_.malformed);
        return;
    }
    alive(source, now_us);  // a reply, perhaps our own echoed, does not get here
    const uint16_t sequence = get_u16(data + 5);
    const uint8_t opcode = data[7];
    const uint8_t *payload = data + SIYI_HEADER_SIZE;
    const size_t length = size - SIYI_OVERHEAD;
    const uint8_t received = motion_allowed() ? 1 : 0;

    switch (opcode) {
    case SDK_RATE:
        if (rate_request(payload, length, source, now_us) && (data[2] & 1)) {
            reply_siyi(source, sequence, opcode, &received, 1, now_us);
        }
        return;
    case SDK_CENTER:
        if (preset_request(payload, length, source, now_us)) {
            reply_siyi(source, sequence, opcode, &received, 1, now_us);
        }
        return;
    case SDK_ANGLE: {
        Motion_Command command = make_command(Motion::ANGLE, source, now_us);
        command.axes = POINTING_AXES;
        if (length == 4 && status_.mounting == Mounting::UNKNOWN &&
            angles_from_wire(get_i16(payload), get_i16(payload + 2), Mounting::UPRIGHT, command.angle_rad)) {
            start_request(source, now_us);
            return;
        }
        if (length != 4 ||
            !angles_from_wire(get_i16(payload), get_i16(payload + 2), status_.mounting, command.angle_rad)) {
            count(counters_.malformed);
            return;
        }
        add_horizon(command);
        submit(command);
        uint8_t pose[12];
        if (pose_fresh(now_us) && sdk_pose(status_, pose)) {
            reply_siyi(source, sequence, opcode, pose, 6, now_us);
        }
        return;
    }
    case SDK_POSE: {
        uint8_t pose[12];
        if (length != 0) {
            count(counters_.malformed);
        } else if (pose_fresh(now_us) && sdk_pose(status_, pose)) {
            reply_siyi(source, sequence, opcode, pose, sizeof(pose), now_us);
        }
        return;
    }
    case SDK_MODE:
        if (length != 0) {
            count(counters_.malformed);
            return;
        }
        {
            const uint8_t mode = motion_mode();
            reply_siyi(source, sequence, SDK_MODE, &mode, 1, now_us);
        }
        return;
    case SDK_STREAM:
        // Nothing is streamed here: only switching a stream off succeeds.
        if (length == 2) {
            const uint8_t done = payload[1] == 0;
            reply_siyi(source, sequence, opcode, &done, 1, now_us);
        } else {
            count(counters_.malformed);
        }
        return;
    case SDK_VERSION:
        if (length == 0) {
            // As in the stock reply, the camera part is zero until the camera has given it.
            // ArduPilot then asks again each second.
            if (source == Link_Source::VEHICLE) {
                delegate(data, size, now_us);
            }
            uint8_t versions[8]{};  // camera, gimbal
            memcpy(versions, camera_version_, sizeof(camera_version_));
            put_u32(versions + 4, config_.firmware_version);
            reply_siyi(source, sequence, opcode, versions, sizeof(versions), now_us);
        } else {
            count(counters_.unsupported);
        }
        return;
    case SDK_HARDWARE:
        if (length == 0 && config_.siyi_hardware_id) {
            uint8_t id[12]{};
            for (size_t i = 0; i < sizeof(id) && config_.siyi_hardware_id[i]; i++) {
                id[i] = static_cast<uint8_t>(config_.siyi_hardware_id[i]);
            }
            reply_siyi(source, sequence, opcode, id, sizeof(id), now_us);
        } else {
            count(counters_.unsupported);
        }
        return;
    case SDK_FUNCTION:
        if (length == 1 && payload[0] >= 3 && payload[0] <= 5) {
            // 3 locks the heading and 4 follows the vehicle from the next rate or stop on.
            // 5 is FPV, which a stabilised gimbal does not offer: the reply shows that.
            // The camera hears of it first: it answers 0A, which ArduPilot asks for next.
            select_mode(static_cast<uint8_t>(payload[0] - 3), now_us);
            const uint8_t mode = motion_mode();
            reply_siyi(source, sequence, SDK_MODE, &mode, 1, now_us);
            return;
        }
        break;
    case SDK_VEHICLE_ATTITUDE: {
        float q[4];
        if (length == EULER_ATTITUDE_SIZE && attitude_from_euler(payload, q)) {
            vehicle_attitude(source == Link_Source::VEHICLE ? Attitude_Source::VEHICLE : Attitude_Source::CAMERA, q, now_us);
            if (source != Link_Source::VEHICLE || !camera_opcode(opcode)) {
                return;
            }
        }
        break;
    }
    default:
        break;
    }
    if (source == Link_Source::VEHICLE && camera_opcode(opcode)) {
        delegate(data, size, now_us);
    } else {
        count(counters_.unsupported);
    }
}

void Link::delegate(const uint8_t *data, size_t size, uint64_t now_us)
{
    // A repeated action, such as the recording toggle, runs once. Queries may repeat,
    // and sequence zero identifies nothing: many clients never number their frames.
    const uint16_t sequence = get_u16(data + 5);
    const uint32_t key = (static_cast<uint32_t>(sequence) << 16) | get_u16(data + size - 2);
    if (sequence != 0 && size > SIYI_OVERHEAD && repeated(recent_delegated_, key, now_us)) {
        count(counters_.duplicates);
        return;
    }
    count(counters_.delegated);
    send_private(Priority::REPLY, FLAG_REQUEST, A8_DELEGATE, data, size, now_us);
}

void Link::reply_siyi(Link_Source source, uint16_t sequence, uint8_t opcode, const uint8_t *payload,
                      size_t size, uint64_t now_us)
{
    uint8_t packet[SIYI_OVERHEAD + 16];
    const size_t built = build_siyi(packet, sizeof(packet), SDK_IS_REPLY, sequence, opcode, payload, size);
    if (source == Link_Source::CAMERA) {
        send_private(Priority::REPLY, FLAG_REPLY, A8_TUNNEL, packet, built, now_us);
    } else {
        external_tx_.push(Priority::REPLY, packet, built, now_us);
    }
}

// ---- MAVLink ----

void Link::mavlink_frame(const Frame &frame)
{
    const Mavlink_View view = view_mavlink(frame.data);
    const uint64_t now_us = frame.receipt_us;

    if (system_id_ && view.system == system_id_ && view.component == config_.component_id) {
        count(counters_.misaddressed);  // our own traffic, echoed
        return;
    }
    if (vehicle_id_ && view.system == vehicle_id_ && view.component == AUTOPILOT_COMPONENT) {
        alive(Link_Source::VEHICLE, now_us);
    }

    if (view.message_id == Mavlink_Id::HEARTBEAT && config_.system_id == 0 && view.component == 1) {
        uint8_t payload[HEARTBEAT_SIZE];
        const bool autopilot = expand_payload(view, payload, sizeof(payload)) && payload[4] != 6 && payload[5] != 8;
        if (autopilot && view.system) {
            autopilot_heartbeat(view.system, now_us);
        }
    }

    bool for_gimbal_only = false;
    if (view.message_id == Mavlink_Id::GIMBAL_DEVICE_SET_ATTITUDE) {
        for_gimbal_only = true;
        uint8_t payload[SET_ATTITUDE_SIZE];
        Motion_Command command = make_command(Motion::ANGLE, Link_Source::VEHICLE, now_us);
        const bool whole = expand_payload(view, payload, sizeof(payload));
        if (whole) {
            directly_addressed(view, payload[30], payload[31], now_us);
        }
        if (!whole) {
            count(counters_.malformed);
        } else if (view.system != vehicle_id_ || view.component != AUTOPILOT_COMPONENT) {
            count(counters_.misaddressed);  // only the vehicle's own gimbal manager may steer
        } else if (system_id_ == 0 || (payload[30] && payload[30] != system_id_) ||
                   (payload[31] && payload[31] != config_.component_id)) {
            count(counters_.misaddressed);
        } else if (!decode_set_attitude(payload, command)) {
            count(counters_.malformed);
        } else {
            add_horizon(command);
            if (command.motion == Motion::RATE) {
                command.expiry_us = now_us + config_.rate_lifetime_us;
            }
            submit(command);
        }
    } else if (view.message_id == Mavlink_Id::ATTITUDE || view.message_id == Mavlink_Id::AUTOPILOT_STATE_FOR_GIMBAL_DEVICE) {
        mavlink_attitude(view, now_us);
    } else if (view.message_id == Mavlink_Id::COMMAND_LONG || view.message_id == Mavlink_Id::COMMAND_INT) {
        uint8_t payload[35];
        const size_t size = view.message_id == Mavlink_Id::COMMAND_LONG ? 33 : 35;
        const bool whole = expand_payload(view, payload, size);
        if (whole) {
            directly_addressed(view, payload[30], payload[31], now_us);
        }
        for_gimbal_only = whole && system_id_ && payload[30] == system_id_ &&
                          payload[31] == config_.component_id;
        mavlink_command(view, now_us);
    }
    if (!for_gimbal_only) {
        count(counters_.forwarded);
        send_private(Priority::FORWARD, FLAG_REQUEST, A8_EXTERNAL, frame.data, frame.size, now_us);
    }
}

// Which vehicle this gimbal belongs to, when no system ID is configured. Heartbeats of other
// vehicles may be forwarded here, and one of them may come first. So:
// 1. the newest autopilot heard is taken only after listening for listen_us,
// 2. an autopilot that addresses this gimbal by component replaces one that never has,
// 3. otherwise the vehicle changes only after 5 s without its heartbeat.
// With several vehicles in radio range a configured system ID is the certain answer.
void Link::autopilot_heartbeat(uint8_t system, uint64_t now_us)
{
    if (!autopilot_heard(system)) {
        memmove(heard_ + 1, heard_, sizeof(heard_) - 1);
        if (heard_[1] == 0) {
            first_heard_us_ = now_us;
        }
        heard_[0] = system;
    }
    if (vehicle_id_ && system != vehicle_id_ && since(now_us, autopilot_us_) > AUTOPILOT_LOST_US) {
        vehicle_id_ = system_id_ = system;
        addressed_ = false;
    }
    if (system == vehicle_id_) {
        autopilot_us_ = now_us;
    }
    adopt_heard(now_us);
}

void Link::adopt_heard(uint64_t now_us)
{
    if (vehicle_id_ == 0 && heard_[0] && since(now_us, first_heard_us_) >= config_.listen_us) {
        vehicle_id_ = system_id_ = heard_[0];
        autopilot_us_ = now_us;
    }
}

bool Link::autopilot_heard(uint8_t system) const
{
    for (const uint8_t heard : heard_) {
        if (system && heard == system) {
            return true;
        }
    }
    return false;
}

void Link::directly_addressed(const Mavlink_View &view, uint8_t target_system, uint8_t target_component, uint64_t now_us)
{
    if (config_.system_id || view.component != AUTOPILOT_COMPONENT || target_component != config_.component_id ||
        !autopilot_heard(view.system) || (target_system != view.system && target_system != system_id_) ||
        (view.system != vehicle_id_ && addressed_ && since(now_us, addressed_us_) <= AUTOPILOT_LOST_US)) {
        return;
    }
    if (view.system != vehicle_id_) {
        vehicle_id_ = view.system;
        autopilot_us_ = now_us;
    }
    system_id_ = target_system;  // the address it already uses for this gimbal
    addressed_ = true;
    addressed_us_ = now_us;
}

// The dedicated message wins over ATTITUDE, which may be on the link as well.
void Link::mavlink_attitude(const Mavlink_View &view, uint64_t now_us)
{
    uint8_t payload[AUTOPILOT_STATE_SIZE];
    float q[4];
    if (vehicle_id_ == 0 || view.system != vehicle_id_ || view.component != AUTOPILOT_COMPONENT) {
        return;
    }
    if (view.message_id == Mavlink_Id::ATTITUDE) {
        if (expand_payload(view, payload, EULER_ATTITUDE_SIZE) && attitude_from_euler(payload, q)) {
            vehicle_attitude(Attitude_Source::VEHICLE, q, now_us);
        }
        return;
    }
    // Byte 51 and 52 address the gimbal, zero meaning everyone.
    if (expand_payload(view, payload, sizeof(payload)) && (!payload[51] || payload[51] == system_id_) &&
        (!payload[52] || payload[52] == config_.component_id)) {
        for (uint8_t i = 0; i < 4; i++) {
            q[i] = get_float(payload + 8 + 4 * i);
        }
        vehicle_attitude(Attitude_Source::DEDICATED, q, now_us);
    }
}

// One source at a time: a better one takes over at once, a lesser one after a silence.
void Link::vehicle_attitude(Attitude_Source source, const float q[4], uint64_t now_us)
{
    float squared = 0.0f;
    for (uint8_t i = 0; i < 4; i++) {
        squared += q[i] * q[i];
    }
    if (!(squared > 0.98f && squared < 1.02f) ||
        (attitude_.valid && source < attitude_source_ && since(now_us, attitude_.receipt_us) <= ATTITUDE_SWITCH_US)) {
        return;
    }
    attitude_source_ = source;
    attitude_.receipt_us = now_us;
    attitude_.valid = true;
    memcpy(attitude_.quaternion_wxyz, q, sizeof(attitude_.quaternion_wxyz));
}

// A stabilised gimbal measures roll and pitch from the horizon whoever asks.
void Link::add_horizon(Motion_Command &command) const
{
    if (config_.stabilised) {
        constexpr uint8_t LEVEL_AXES = (1U << ROLL_AXIS) | (1U << PITCH_AXIS);
        command.earth_axes = static_cast<uint8_t>(command.earth_axes | (command.axes & LEVEL_AXES));
    }
}

void Link::mavlink_command(const Mavlink_View &view, uint64_t now_us)
{
    const bool is_long = view.message_id == Mavlink_Id::COMMAND_LONG;
    uint8_t payload[35];
    if (!expand_payload(view, payload, is_long ? 33 : 35)) {
        count(counters_.malformed);
        return;
    }
    const uint16_t command = get_u16(payload + 28);
    const uint8_t system = payload[30];
    const uint8_t component = payload[31];
    if (system_id_ == 0 || (system && system != system_id_) || (component && component != config_.component_id)) {
        return;  // for somebody else, and already on its way to the camera
    }
    const bool direct = system != 0 && component != 0;
    if (!direct) {
        // Answer a broadcast request for our messages. Leave its acknowledgement to others.
        if (is_long && command == MAV_CMD_REQUEST_MESSAGE) {
            run_command(command, payload, now_us);
        }
        return;
    }
    const Mav_Result result = is_long ? run_command(command, payload, now_us) : Mav_Result::COMMAND_LONG_ONLY;
    if (result == Mav_Result::UNSUPPORTED) {
        count(counters_.unsupported);
    }
    uint8_t ack[COMMAND_ACK_SIZE];
    encode_ack(ack, command, result, view.system, view.component);
    send_mavlink(Priority::REPLY, Mavlink_Id::COMMAND_ACK, ack, sizeof(ack), now_us);
}

Mav_Result Link::run_command(uint16_t command, const uint8_t *payload, uint64_t now_us)
{
    const float message = get_float(payload);
    if (command == MAV_CMD_REQUEST_MESSAGE) {
        if (message == static_cast<float>(Mavlink_Id::GIMBAL_DEVICE_INFORMATION)) {
            uint8_t information[DEVICE_INFORMATION_SIZE];
            encode_information(information, config_, static_cast<uint32_t>(now_us / 1000));
            send_mavlink(Priority::REPLY, Mavlink_Id::GIMBAL_DEVICE_INFORMATION, information,
                         sizeof(information), now_us);
            return Mav_Result::ACCEPTED;
        }
        if (message == static_cast<float>(Mavlink_Id::GIMBAL_DEVICE_ATTITUDE_STATUS)) {
            if (!pose_fresh(now_us)) {
                return Mav_Result::TEMPORARILY_REJECTED;
            }
            send_attitude_status(Priority::REPLY, now_us);
            return Mav_Result::ACCEPTED;
        }
        return Mav_Result::UNSUPPORTED;
    }
    if (command == MAV_CMD_SET_MESSAGE_INTERVAL) {
        const float interval_us = get_float(payload + 4);
        if (message != static_cast<float>(Mavlink_Id::GIMBAL_DEVICE_ATTITUDE_STATUS)) {
            return Mav_Result::UNSUPPORTED;
        }
        if (interval_us == -1.0f) {
            status_interval_us_ = 0;
        } else if (interval_us == 0.0f) {
            status_interval_us_ = STATUS_INTERVAL_DEFAULT_US;
        } else if (interval_us > 0.0f && interval_us <= 60.0e6f) {
            const uint32_t requested = static_cast<uint32_t>(interval_us);
            status_interval_us_ = requested < STATUS_INTERVAL_MIN_US ? STATUS_INTERVAL_MIN_US : requested;
        } else {
            return Mav_Result::DENIED;
        }
        return Mav_Result::ACCEPTED;
    }
    return Mav_Result::UNSUPPORTED;
}

void Link::send_mavlink(Priority priority, uint32_t id, const uint8_t *payload, size_t size, uint64_t now_us)
{
    uint8_t packet[12 + DEVICE_INFORMATION_SIZE];
    const size_t built = build_mavlink2(packet, sizeof(packet), mavlink_sequence_, system_id_,
                                        config_.component_id, id, payload, size);
    if (external_tx_.push(priority, packet, built, now_us)) {
        mavlink_sequence_++;
    }
}

void Link::send_attitude_status(Priority priority, uint64_t now_us)
{
    uint8_t payload[ATTITUDE_STATUS_SIZE];
    encode_attitude_status(payload, status_, static_cast<uint32_t>(status_.pose_us / 1000));
    send_mavlink(priority, Mavlink_Id::GIMBAL_DEVICE_ATTITUDE_STATUS, payload, sizeof(payload), now_us);
}

// ---- Motion requests ----

Motion_Command Link::make_command(Motion motion, Link_Source source, uint64_t now_us) const
{
    Motion_Command command{};
    command.receipt_us = now_us;
    command.expiry_us = now_us + (motion == Motion::RATE         ? config_.rate_lifetime_us
                                  : motion == Motion::KEEP_ALIVE ? config_.keep_alive_lifetime_us
                                                                 : config_.angle_lifetime_us);
    command.source = source;
    command.motion = motion;
    return command;
}

// How the gimbal is mounted shows only once its motors have levelled the camera, and no direction can
// be told before that. So a first request for motion starts the gimbal, which then centres.
void Link::start_request(Link_Source source, uint64_t now_us)
{
    Motion_Command command = make_command(Motion::CENTER, source, now_us);
    command.axes = POINTING_AXES;
    submit(command);
}

bool Link::rate_request(const uint8_t *payload, size_t size, Link_Source source, uint64_t now_us)
{
    Motion_Command command = make_command(Motion::RATE, source, now_us);
    command.axes = POINTING_AXES;
    if (!stop_rates(payload, size) && size == 2 && status_.mounting == Mounting::UNKNOWN &&
        rates_from_wire(static_cast<int8_t>(payload[0]), static_cast<int8_t>(payload[1]), Mounting::UPRIGHT,
                        command.rate_rads)) {
        start_request(source, now_us);
        return true;
    }
    if (size != 2 || !rates_from_wire(static_cast<int8_t>(payload[0]), static_cast<int8_t>(payload[1]),
                                      status_.mounting, command.rate_rads)) {
        count(counters_.malformed);
        return false;
    }
    if (command.rate_rads[PITCH_AXIS] == 0.0f && command.rate_rads[YAW_AXIS] == 0.0f) {
        command = make_command(Motion::HOLD, source, now_us);
        command.axes = POINTING_AXES;
    }
    add_horizon(command);
    if (config_.stabilised && yaw_lock_) {
        command.earth_axes |= 1U << YAW_AXIS;  // SIYI lock mode: rates and stops hold the heading
    }
    submit(command);
    return true;
}

// 1 centres both axes, 2 centres yaw and looks down, 3 centres yaw, 4 looks down.
bool Link::preset_request(const uint8_t *payload, size_t size, Link_Source source, uint64_t now_us)
{
    if (size != 1 || payload[0] < 1 || payload[0] > 4) {
        count(counters_.malformed);
        return false;
    }
    const bool down = payload[0] == 2 || payload[0] == 4;
    Motion_Command command = make_command(down ? Motion::ANGLE : Motion::CENTER, source, now_us);
    command.axes = payload[0] == 3 ? 1U << YAW_AXIS : payload[0] == 4 ? 1U << PITCH_AXIS : POINTING_AXES;
    if (down) {
        add_horizon(command);
    }
    command.angle_rad[PITCH_AXIS] = down ? config_.angle_min_rad[PITCH_AXIS] : 0.0f;
    submit(command);
    return true;
}

// Who may take control from whom. The controller gives control to the source of the last
// request that carries takeover, and polls or replies never carry it.
// - The vehicle takes it at once with any request, a stop included.
// - The camera link, which also carries the web page and tracking, may take it only when the
//   vehicle has sent neither motion nor a stop for vehicle_hold_us, and never from a
//   diagnostic session. An autopilot that streams targets, even zero rates, is in control.
// - A camera stop cannot end the vehicle's motion. The camera program sends stops by itself,
//   at startup, after each web pulse and when tracking ends. Linux stops everyone with 6B/63.
void Link::submit(const Motion_Command &request)
{
    if (!motion_allowed()) {
        count(counters_.refused);
        return;
    }
    Motion_Command command = request;
    if (command.source == Link_Source::VEHICLE) {
        command.takeover = true;
        vehicle_request_us_ = command.receipt_us;
        has_vehicle_request_ = true;
    } else {
        command.takeover = command.motion != Motion::HOLD && control_free(command.receipt_us);
    }
    const uint8_t slot = index(command.source);
    if (has_pending_[slot] && pending_[slot].motion != Motion::KEEP_ALIVE) {
        count(counters_.superseded);
    }
    pending_[slot] = command;
    has_pending_[slot] = true;
    count(counters_.commands);
}

// A valid frame shows that its sender is present. It never replaces a real request.
void Link::alive(Link_Source source, uint64_t now_us)
{
    const uint8_t slot = index(source);
    if (!motion_allowed() || has_pending_[slot] || since(now_us, alive_us_[slot]) < ALIVE_INTERVAL_US) {
        return;
    }
    alive_us_[slot] = now_us;
    pending_[slot] = make_command(Motion::KEEP_ALIVE, source, now_us);
    has_pending_[slot] = true;
}

bool Link::control_free(uint64_t now_us) const
{
    return status_.owner != APCAM_GMCU_OWNER_DIAGNOSTIC &&
           (!has_vehicle_request_ || since(now_us, vehicle_request_us_) >= config_.vehicle_hold_us);
}

// Whether a newer motion or stop frame from the camera came before this one. Stops always
// pass. A large step back is a restarted camera, which cannot return within the window.
bool Link::older_motion(uint16_t sequence, bool stop, uint64_t now_us)
{
    const int16_t ahead = static_cast<int16_t>(sequence - last_motion_sequence_);
    if (has_last_motion_ && ahead < 0 && ahead > -REORDER_FRAMES &&
        since(now_us, last_motion_us_) < REPEAT_WINDOW_US) {
        return !stop;
    }
    has_last_motion_ = true;
    last_motion_sequence_ = sequence;
    last_motion_us_ = now_us;
    return false;
}

// SIYI numbers: 0 lock, 1 follow, 2 FPV. A stabilised gimbal offers the first two and joint
// control only the third. The answer is always the mode in use, never the one asked for.
uint8_t Link::motion_mode() const
{
    return config_.stabilised ? (yaw_lock_ ? 0 : 1) : status_.motion_mode;
}

void Link::select_mode(uint8_t mode, uint64_t now_us)
{
    if (config_.stabilised && mode <= 1) {
        yaw_lock_ = mode == 0;
    }
    const uint8_t used = motion_mode();
    send_private(Priority::REPLY, FLAG_REPLY, A8_MODE, &used, 1, now_us);
}

bool Link::repeated(Recent &recent, uint32_t key, uint64_t now_us)
{
    for (const Seen &seen : recent.entry) {
        if (seen.used && seen.key == key && since(now_us, seen.time_us) < REPEAT_WINDOW_US) {
            return true;
        }
    }
    recent.entry[recent.next] = {now_us, key, true};
    recent.next = static_cast<uint8_t>((recent.next + 1) % (sizeof(recent.entry) / sizeof(recent.entry[0])));
    return false;
}

bool Link::pose_fresh(uint64_t now_us) const
{
    // A frame recovered after a pause can be slightly older than the newest pose.
    const uint64_t age_us = now_us >= status_.pose_us ? now_us - status_.pose_us : status_.pose_us - now_us;
    if (!status_.pose_valid || age_us > config_.pose_max_age_us) {
        return false;
    }
    for (uint8_t i = 0; i < AXES; i++) {
        if (!__builtin_isfinite(status_.angle_rad[i]) || !__builtin_isfinite(status_.rate_rads[i])) {
            return false;
        }
    }
    return true;
}

}  // namespace Protocol
}  // namespace Gimbal
