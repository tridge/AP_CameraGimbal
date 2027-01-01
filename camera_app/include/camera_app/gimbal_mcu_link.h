#pragma once
// Linux half of the additions in apcam/gimbal_mcu_link.h: the MCU's last status
// and a queue which handles one parameter request at a time.
#include "apcam/gimbal_mcu_link.h"
#include <errno.h>
#include <math.h>
#include <netinet/in.h>

class ca_gimbal_mcu_link {
public:
    typedef int (*send_fn)(void *opaque, uint8_t command, const uint8_t *payload, size_t length);
    typedef void (*done_fn)(void *opaque, const sockaddr_in &peer, const apcam_gmcu_ipc &reply);

    static constexpr uint32_t ATTEMPT_MS = 250, ATTEMPTS = 3, START_MS = 2000, FORGET_MS = 10000;

    bool known() const { return known_; }
    bool fresh(uint64_t now) const { return known_ && now - status_ms_ <= APCAM_GMCU_FRESH_MS; }
    uint32_t age(uint64_t now) const { return known_ ? (uint32_t)(now - status_ms_) : UINT32_MAX; }
    const apcam_gmcu_status &status() const { return status_; }
    // All zero until the MCU has sent it. Meaningful while fresh().
    const apcam_gmcu_health_report &health() const { return health_; }

    // As in the MCU's own MAVLink heartbeat: a fault, or a horizon that may be off.
    bool critical(uint64_t now) const
    {
        return fresh(now) && (status_.state == APCAM_GMCU_FAULT || (health_.flags & APCAM_GMCU_HORIZON_DEGRADED));
    }

    // Motors off until the power is switched off and on.
    bool latched(uint64_t now) const { return fresh(now) && (health_.flags & APCAM_GMCU_MOTORS_LATCHED); }

    // A source outside Linux holds the MCU's motion lease, and would keep it.
    bool owned_elsewhere(uint64_t now) const
    {
        return fresh(now) && !(status_.flags & APCAM_GMCU_CONTROL_FREE) && status_.owner != APCAM_GMCU_OWNER_NONE &&
               status_.owner != APCAM_GMCU_OWNER_CAMERA && status_.owner != APCAM_GMCU_OWNER_WEB;
    }
    // Why new web motion is refused, or 0. Firmware without STATUS behaves as stock.
    int motion_error(uint64_t now) const
    {
        if (!known_) return 0;
        if (!fresh(now)) return -ENOTCONN;
        if (latched(now)) return -ECANCELED;
        if (owned_elsewhere(now)) return -EPERM;
        return status_.state == APCAM_GMCU_ACTIVE ? 0 : -EAGAIN;
    }

    // 0 when queued: done() is then called exactly once.
    int submit(const apcam_gmcu_ipc &request, const sockaddr_in &peer, uint64_t now)
    {
        if (!known_) return -ENODEV;
        if (!fresh(now)) return -ENOTCONN;
        if (request.action == APCAM_GMCU_IPC_DISARM) {
            // Never queued behind settings.
            if (!(status_.flags & APCAM_GMCU_HAS_DISARM)) return -EOPNOTSUPP;
            if (disarm_.wanted) return -EBUSY;
            disarm_ = {true, request, peer, next_number(now), 0, now};
            return 0;
        }
        if (count_ == QUEUE) return -EBUSY;
        if (request.action == APCAM_GMCU_IPC_WRITE &&
            (!request.request || !request.param.name[0] || !isfinite(request.value))) return -EINVAL;
        operation &op = queue_[(head_ + count_++) % QUEUE];
        op.ipc = request;
        op.ipc.param.name[APCAM_GMCU_NAME] = '\0';
        op.peer = peer;
        op.submitted_ms = now;
        return 0;
    }

    void receive(uint8_t command, const uint8_t *payload, size_t length, uint64_t now)
    {
        if (command == APCAM_GMCU_STATUS) {
            if (apcam_gmcu_parse_status(payload, length, &status_)) {
                known_ = true;
                status_ms_ = now;
            }
            return;
        }
        if (command == APCAM_GMCU_HEALTH) {
            if (apcam_gmcu_parse_health(payload, length, &health_)) health_unanswered_ = true;
            return;
        }
        if (command == APCAM_GMCU_DISARM) {
            if (disarm_.wanted && length == APCAM_GMCU_DISARM_REPLY_SIZE && !payload[8] &&
                apcam_gmcu_get_u32(payload) == disarm_.number) disarm_.confirmed = true;
            return;
        }
        if (stage_ == IDLE) return;
        operation &op = queue_[head_];
        if (command == APCAM_GMCU_PARAM_READ && stage_ != WRITE) {
            apcam_gmcu_param param;
            if (!apcam_gmcu_parse_param(payload, length, &param)) return;
            const bool write = op.ipc.action == APCAM_GMCU_IPC_WRITE;
            if (param.index != (write ? APCAM_GMCU_BY_NAME : op.ipc.param.index) ||
                (write && strcmp(param.name, op.ipc.param.name))) return;
            read_reply(op, param, now);
        } else if (command == APCAM_GMCU_PARAM_WRITE && stage_ == WRITE && length == APCAM_GMCU_WRITE_REPLY_SIZE &&
                   apcam_gmcu_get_u32(payload) == write_number_) {
            static const int errors[] = {0, -ENOENT, -ERANGE, -EBUSY, -EIO, -EROFS};
            const uint8_t result = payload[20];
            if (result == APCAM_GMCU_STORED) enter(READ_BACK, now);
            else finish(result < sizeof(errors) / sizeof(errors[0]) ? errors[result] : -EIO);
        }
    }

    void update(uint64_t now, bool pose_fresh, send_fn send, void *send_opaque, done_fn done, void *done_opaque)
    {
        // Other firmware was installed: the pose arrives but STATUS no longer does.
        if (known_ && pose_fresh && now - status_ms_ > FORGET_MS) {
            known_ = false;
            health_ = {};
        }
        update_disarm(now, send, send_opaque, done, done_opaque);
        if (health_unanswered_) {
            // The MCU allows no motion before this.
            health_unanswered_ = false;
            uint8_t payload[APCAM_GMCU_HEALTH_ANSWER_SIZE];
            apcam_gmcu_put_u32(payload, health_.boot_id);
            (void)send(send_opaque, APCAM_GMCU_HEALTH, payload, sizeof(payload));
        }
        for (;;) {
            if (finished_) {
                const operation op = queue_[head_];
                head_ = (head_ + 1) % QUEUE;
                count_--;
                stage_ = IDLE;
                finished_ = false;
                if (done) done(done_opaque, op.peer, op.ipc);
            }
            if (!count_) return;
            if (stage_ == IDLE) start(now);
            if (finished_) continue;
            if (now < next_ms_) return;
            if (attempts_ == ATTEMPTS) {
                finish(-ETIMEDOUT);
                continue;
            }
            attempts_++;
            next_ms_ = now + ATTEMPT_MS;
            if (fresh(now)) transmit(send, send_opaque);
            return;
        }
    }

private:
    enum stage { IDLE, READ, WRITE, READ_BACK };
    static constexpr unsigned QUEUE = 8, HISTORY = 16;
    struct operation {
        apcam_gmcu_ipc ipc;
        sockaddr_in peer;
        uint64_t submitted_ms;
    };
    struct disarm_request {
        bool wanted;
        apcam_gmcu_ipc ipc;
        sockaddr_in peer;
        uint32_t number;
        unsigned attempts;
        uint64_t next_ms;
        bool confirmed = false;
    };
    struct stored_write {
        uint32_t request;
        float value;
        apcam_gmcu_param param;
    };

    // The MCU's numbers are not the client's. They start from the clock, so that a
    // restarted application does not repeat the last one.
    uint32_t next_number(uint64_t now)
    {
        number_ = number_ ? number_ + 1 : (uint32_t)now;
        if (!number_) number_ = 1;
        return number_;
    }
    void update_disarm(uint64_t now, send_fn send, void *send_opaque, done_fn done, void *done_opaque)
    {
        if (!disarm_.wanted) return;
        const bool failed = !disarm_.confirmed && now >= disarm_.next_ms && disarm_.attempts == ATTEMPTS;
        if (disarm_.confirmed || failed) {
            disarm_.wanted = false;
            disarm_.ipc.result = failed ? -ETIMEDOUT : 0;
            if (done) done(done_opaque, disarm_.peer, disarm_.ipc);
        } else if (now >= disarm_.next_ms) {
            disarm_.attempts++;
            disarm_.next_ms = now + ATTEMPT_MS;
            uint8_t payload[APCAM_GMCU_DISARM_SIZE];
            apcam_gmcu_put_u32(payload, disarm_.number);
            apcam_gmcu_put_u32(payload + 4, status_.boot_id);  // of now: a restarted MCU refuses the old one
            (void)send(send_opaque, APCAM_GMCU_DISARM, payload, sizeof(payload));
        }
    }
    void enter(stage next, uint64_t now)
    {
        if (next == WRITE) write_number_ = next_number(now);
        stage_ = next;
        attempts_ = 0;
        next_ms_ = now;
    }
    void finish(int result)
    {
        queue_[head_].ipc.result = result;
        finished_ = true;
    }
    void start(uint64_t now)
    {
        operation &op = queue_[head_];
        if (op.ipc.action == APCAM_GMCU_IPC_WRITE) {
            for (const stored_write &old : history_) {
                if (old.request != op.ipc.request) continue;
                // A retry of a confirmed write only repeats its answer.
                if (strcmp(old.param.name, op.ipc.param.name) || old.value != op.ipc.value) {
                    finish(-EEXIST);
                } else {
                    op.ipc.param = old.param;
                    op.ipc.unchanged = 1;
                    finish(0);
                }
                return;
            }
        }
        // The client has nearly given up, so do not begin.
        if (now - op.submitted_ms > START_MS) finish(-EBUSY);
        else enter(READ, now);
    }
    void read_reply(operation &op, const apcam_gmcu_param &param, uint64_t now)
    {
        if (param.type > 1) { finish(-ENOENT); return; }
        if (!isfinite(param.value) || !isfinite(param.minimum) || !isfinite(param.maximum) ||
            !isfinite(param.default_value)) { finish(-EIO); return; }
        const float wanted = op.ipc.value;
        if (op.ipc.action == APCAM_GMCU_IPC_READ) {
            op.ipc.param = param;
            finish(0);
        } else if (stage_ == READ_BACK) {
            op.ipc.param = param;
            if (param.value != wanted) { finish(-EIO); return; }
            remember(op);
            finish(0);
        } else {
            op.ipc.param = param;
            if (!param.writable) finish(-EROFS);
            else if (wanted < param.minimum || wanted > param.maximum) finish(-ERANGE);
            else if (param.type == 1 && wanted != roundf(wanted)) finish(-EINVAL);
            else if (param.value == wanted && !(status_.flags & APCAM_GMCU_UNSAVED)) {
                op.ipc.unchanged = 1;
                remember(op);
                finish(0);
            } else enter(WRITE, now);
        }
    }
    void remember(const operation &op)
    {
        history_[next_history_++ % HISTORY] = {op.ipc.request, op.ipc.value, op.ipc.param};
    }
    void transmit(send_fn send, void *opaque)
    {
        const apcam_gmcu_ipc &ipc = queue_[head_].ipc;
        uint8_t payload[APCAM_GMCU_WRITE_SIZE] = {};
        if (stage_ == WRITE) {
            apcam_gmcu_put_u32(payload, write_number_);
            memcpy(payload + 4, ipc.param.name, strnlen(ipc.param.name, APCAM_GMCU_NAME));
            apcam_gmcu_put_float(payload + 20, ipc.value);
            (void)send(opaque, APCAM_GMCU_PARAM_WRITE, payload, APCAM_GMCU_WRITE_SIZE);
            return;
        }
        if (ipc.action == APCAM_GMCU_IPC_WRITE) {
            payload[0] = APCAM_GMCU_BY_NAME;
            memcpy(payload + 1, ipc.param.name, strnlen(ipc.param.name, APCAM_GMCU_NAME));
        } else {
            payload[0] = ipc.param.index;
        }
        (void)send(opaque, APCAM_GMCU_PARAM_READ, payload, APCAM_GMCU_READ_SIZE);
    }

    apcam_gmcu_status status_ {};
    apcam_gmcu_health_report health_{};
    bool health_unanswered_ = false;
    disarm_request disarm_ {};
    uint32_t number_ = 0, write_number_ = 0;
    uint64_t status_ms_ = 0, next_ms_ = 0;
    bool known_ = false, finished_ = false;
    stage stage_ = IDLE;
    unsigned attempts_ = 0, head_ = 0, count_ = 0, next_history_ = 0;
    operation queue_[QUEUE] {};
    stored_write history_[HISTORY] {};
};
