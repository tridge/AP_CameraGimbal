// Both serial links of the A8 gimbal MCU: the private camera link and the external
// SDK and MAVLink connector.
//
// Call every method from one context. Interrupt or DMA code only moves raw bytes.
// Bytes received before construction or a reset are the caller's to discard.
#pragma once

#include "frames.h"
#include "mavlink_device.h"
#include "tx_queue.h"
#include "types.h"

namespace Gimbal {
namespace Protocol {

class Link {
public:
    explicit Link(const Config &config, Settings_Port *settings = nullptr);

    void receive_camera(uint8_t byte, uint64_t now_us);
    void receive_external(uint8_t byte, uint64_t now_us);

    // Timeouts and telemetry. Call at least every few milliseconds.
    void update(uint64_t now_us, const Status &status);

    // The next motion request in order of receipt, at most once each. Only the newest
    // request of each source is kept, and never beyond its expiry.
    bool take_command(uint64_t now_us, Motion_Command &command);

    // True once for each 6B/63. The caller must then disarm the controller before the next
    // update(), which answers when the state has left ACTIVE.
    bool take_disarm();

    // Bytes the port may transmit now.
    size_t pull_camera(uint8_t *out, size_t capacity, uint64_t now_us);
    size_t pull_external(uint8_t *out, size_t capacity, uint64_t now_us);

    const Vehicle_Attitude &attitude() const { return attitude_; }
    const Link_Counters &counters() const { return counters_; }
    const Scanner_Counters &camera_rx() const { return camera_scanner_.counters(); }
    const Scanner_Counters &external_rx() const { return external_scanner_.counters(); }
    const Scanner_Counters &camera_stream_rx() const { return camera_stream_.counters(); }
    const Tx_Counters &camera_tx() const { return camera_tx_.counters(); }
    const Tx_Counters &external_tx() const { return external_tx_.counters(); }

private:
    struct Seen {
        uint64_t time_us;
        uint32_t key;
        bool used;
    };
    struct Recent {
        Seen entry[8];
        uint8_t next;
    };

    void camera_frame(const Frame &frame);
    void camera_stream_frame(const Frame &frame);
    void external_frame(const Frame &frame);
    void siyi_request(const uint8_t *data, size_t size, Link_Source source, uint64_t now_us);
    void delegate(const uint8_t *data, size_t size, uint64_t now_us);
    void mavlink_frame(const Frame &frame);
    void mavlink_attitude(const Mavlink_View &view, uint64_t now_us);
    enum class Attitude_Source : uint8_t { CAMERA, VEHICLE, DEDICATED };  // rising preference
    void vehicle_attitude(Attitude_Source source, const float q[4], uint64_t now_us);
    void add_horizon(Motion_Command &command) const;
    void mavlink_command(const Mavlink_View &view, uint64_t now_us);
    Mav_Result run_command(uint16_t command, const uint8_t *payload, uint64_t now_us);

    bool rate_request(const uint8_t *payload, size_t size, Link_Source source, uint64_t now_us);
    bool preset_request(const uint8_t *payload, size_t size, Link_Source source, uint64_t now_us);
    bool motion_allowed() const { return config_.accept_motion && !status_.motors_latched && (!config_.camera_must_answer || camera_answered_); }
    void submit(const Motion_Command &command);
    void start_request(Link_Source source, uint64_t now_us);
    void alive(Link_Source source, uint64_t now_us);
    bool control_free(uint64_t now_us) const;
    bool older_motion(uint16_t sequence, bool stop, uint64_t now_us);
    uint8_t motion_mode() const;
    void select_mode(uint8_t mode, uint64_t now_us);
    void autopilot_heartbeat(uint8_t system, uint64_t now_us);
    void directly_addressed(const Mavlink_View &view, uint8_t target_system, uint8_t target_component, uint64_t now_us);
    void adopt_heard(uint64_t now_us);
    bool autopilot_heard(uint8_t system) const;
    void disarm_request(const uint8_t *payload, size_t size, uint64_t now_us);
    void answer_disarm(uint64_t now_us);
    Motion_Command make_command(Motion motion, Link_Source source, uint64_t now_us) const;
    static bool repeated(Recent &recent, uint32_t key, uint64_t now_us);

    void send_status(uint64_t now_us);
    void send_health(uint64_t now_us);
    void read_setting(const uint8_t *payload, size_t size, uint64_t now_us);
    void write_setting(const uint8_t *payload, size_t size, uint64_t now_us);
    bool find_setting(const uint8_t name[APCAM_GMCU_NAME], apcam_gmcu_param &param) const;

    bool pose_fresh(uint64_t now_us) const;
    void send_private(Priority priority, uint8_t flags, uint8_t command, const uint8_t *payload,
                      size_t size, uint64_t now_us);
    void reply_siyi(Link_Source source, uint16_t sequence, uint8_t opcode, const uint8_t *payload,
                    size_t size, uint64_t now_us);
    void send_mavlink(Priority priority, uint32_t id, const uint8_t *payload, size_t size,
                      uint64_t now_us);
    void send_attitude_status(Priority priority, uint64_t now_us);

    Config config_;
    Settings_Port *settings_;
    Status status_{};
    Scanner<scan_a8, A8_FRAME_MAX> camera_scanner_;
    Scanner<scan_external, MAVLINK_FRAME_MAX> external_scanner_;
    Scanner<scan_camera_stream, MAVLINK_FRAME_MAX> camera_stream_;
    Tx_Queue<1024, 2048, 256> camera_tx_;
    Tx_Queue<1024, 2048, 256> external_tx_;
    Motion_Command pending_[LINK_SOURCE_COUNT]{};
    bool has_pending_[LINK_SOURCE_COUNT]{};
    Vehicle_Attitude attitude_{};
    Attitude_Source attitude_source_{Attitude_Source::CAMERA};
    bool yaw_lock_{};  // SIYI motion mode, follow until told otherwise
    uint64_t alive_us_[LINK_SOURCE_COUNT]{};
    Recent recent_motion_{};
    Recent recent_delegated_{};
    Link_Counters counters_{};
    uint8_t write_reply_[APCAM_GMCU_WRITE_REPLY_SIZE]{};
    bool has_write_reply_{};
    bool camera_answered_{};
    bool disarm_wanted_{};
    bool disarm_unanswered_{};
    uint32_t disarm_request_{};
    uint8_t camera_version_[4]{};  // patch, minor, major, model as the camera last said
    uint64_t vehicle_request_us_{};
    bool has_vehicle_request_{};
    uint64_t last_motion_us_{};
    uint16_t last_motion_sequence_{};
    bool has_last_motion_{};
    uint64_t link_status_us_{};
    bool link_status_started_{};
    uint64_t pose_sent_us_{};
    uint64_t heartbeat_us_{};
    uint64_t status_sent_us_{};
    uint64_t autopilot_us_{};    // last heartbeat of the vehicle
    uint64_t addressed_us_{};    // last time the vehicle addressed this gimbal
    uint64_t first_heard_us_{};  // first autopilot heartbeat while no vehicle is known
    uint8_t heard_[4]{};         // autopilots heard, newest first
    bool addressed_{};
    uint8_t vehicle_id_;         // whose requests count. system_id_ is our own, normally the same
    uint32_t pose_interval_us_{100000};  // stock streams at 10 Hz before any request
    uint32_t status_interval_us_{100000};
    uint16_t private_sequence_{1};
    uint8_t mavlink_sequence_{};
    uint8_t system_id_;
    bool heartbeat_started_{};
};

}  // namespace Protocol
}  // namespace Gimbal
