#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "camera_app/manual_control.h"
#include "camera_app/backend.h"
#include "camera_app/media.h"
#include "camera_app/mavlink_server.h"
#include "camera_app/log.h"
#include "apcam/target.h"
#if APCAM_HAVE_SIYI && !defined(CAMERA_APP_ZT30_RAM)
#include "camera_app/siyi_gyro.h"
#define HAVE_SIYI_GYRO 1
#else
#define HAVE_SIYI_GYRO 0
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000U + t.tv_nsec / 1000000U;
}
static int stop_motion(struct ca_manual_control *c)
{
    c->executing = true;
    int result = ca_backend_set_gimbal_rates(c->backend, 0, 0);
    c->executing = false;
    /* Retry on transport errors, rather than forgetting a moving gimbal. */
    c->stop_ms = result ? now_ms() + 20U : 0;
    return result;
}
static int token_create(uint8_t token[16])
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t used = 0;
    while (used < 16) {
        ssize_t n = read(fd, token + used, 16 - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            return -1;
        }
        used += (size_t)n;
    }
    close(fd);
    return 0;
}
#if HAVE_SIYI_GYRO
// Present while the motors are released, so a restarted app can enable them.
static bool motors_off_path(char (&path)[PATH_MAX])
{
    const char *ready = getenv("CAMERA_APP_READY_PATH");
    if (!ready || !*ready) ready = "/run/camera-app.ready";
    return snprintf(path, sizeof(path), "%s.motors-off", ready) < (int)sizeof(path);
}

static bool mark_motors_off(void)
{
    char path[PATH_MAX];
    if (!motors_off_path(path)) return false;
    const int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    close(fd);
    return true;
}

static void clear_motors_off(void)
{
    char path[PATH_MAX];
    if (motors_off_path(path)) (void)unlink(path);
}

// The camera owns the whole transaction, including drive recovery if the
// browser disconnects. Use the manual-control exclusion without a client lease.
static void finish_gyro(ca_manual_control *c, apcam_gyro_result result, uint64_t now)
{
    if (c->gyro_phase != ca_manual_control::Check && c->gyro_phase != ca_manual_control::Discard) {
        if (c->gyro_phase != ca_manual_control::Restore) {
            c->gyro_phase = ca_manual_control::Restore;
            c->gyro_deadline_ms = now + 2000;
            c->enable_writes = 0;
        }
        // Drive enable is unacknowledged. Space out three copies so a
        // dropped frame or a busy MCU need not leave the motors off.
        const bool sent = ca_backend_gyro_command(c->backend, CA_GIMBAL_DRIVE, 1) == 0;
        now = now_ms();
        if (sent) c->enable_writes++;
        if (c->enable_writes < 3) {
            // Report a prolonged failure, but keep ownership and retry.
            const bool failed = !sent && now >= c->gyro_deadline_ms;
            c->gyro_result = failed ? APCAM_GYRO_RESTORE_FAILED : result;
            c->gyro_next_ms = now + (failed ? 1000 : 100);
            return;
        }
        clear_motors_off();
    }
    c->gyro_result = result;
    c->gyro_phase = ca_manual_control::Idle;
    c->active = false;
    ca_log("gyro calibration finished, result=%d", result);
}

static void update_gyro(ca_manual_control *c, uint64_t now)
{
    auto &gyro = ca_backend_gyro(c->backend);
    if (c->gyro_phase == ca_manual_control::Restore) {
        if (now >= c->gyro_next_ms) finish_gyro(c, c->gyro_result, now);
        return;
    }
    if (now >= c->gyro_deadline_ms) {
        finish_gyro(c, APCAM_GYRO_TIMEOUT, now);
        return;
    }
    if (ca_mavlink_server_armed(c->mavlink)) {
        finish_gyro(c, APCAM_GYRO_FAILED, now);
        return;
    }
    if (c->gyro_phase == ca_manual_control::Check) {
        if (!gyro.checked_motion) return;
        if (gyro.moving) {
            finish_gyro(c, APCAM_GYRO_MOVING, now);
            return;
        }
        // Discard any previous completion before releasing the motors.
        gyro.poll_received = false;
        c->gyro_phase = ca_manual_control::Discard;
        if (ca_backend_gyro_command(c->backend, CA_GYRO_CALIBRATION, 0) < 0)
            finish_gyro(c, APCAM_GYRO_FAILED, now_ms());
        else
            c->gyro_deadline_ms = now_ms() + 1500;
    } else if (c->gyro_phase == ca_manual_control::Discard) {
        if (!gyro.poll_received) return;
        if (!mark_motors_off()) {
            ca_log("gyro calibration: cannot record motor release: %s", strerror(errno));
            finish_gyro(c, APCAM_GYRO_FAILED, now);
            return;
        }
        c->gyro_phase = ca_manual_control::Settle;
        if (ca_backend_gyro_command(c->backend, CA_GIMBAL_DRIVE, 0) < 0) {
            finish_gyro(c, APCAM_GYRO_FAILED, now_ms());
            return;
        }
        now = now_ms();
        c->gyro_next_ms = now + 1500;
        c->gyro_deadline_ms = now + 10000;
    } else if (c->gyro_phase == ca_manual_control::Settle) {
        if (now < c->gyro_next_ms) return;
        // Start once. An acknowledged poll consumes the completion code.
        c->gyro_phase = ca_manual_control::Start;
        if (ca_backend_gyro_command(c->backend, CA_GYRO_CALIBRATION, 1) < 0)
            finish_gyro(c, APCAM_GYRO_FAILED, now_ms());
        else
            c->gyro_next_ms = now_ms() + 250;
    } else if (c->gyro_phase == ca_manual_control::Start) {
        if (now < c->gyro_next_ms) return;
        // Only polls return a result, so any seen so far is from an earlier run.
        gyro.result = 0;
        c->gyro_phase = ca_manual_control::Sample;
        (void)ca_backend_gyro_command(c->backend, CA_GYRO_CALIBRATION, 0);
        c->gyro_next_ms = now_ms() + 250;
    } else if (gyro.result) {
        const auto result = gyro.result == 1 ? APCAM_GYRO_SAVED :
                            gyro.result == 2 ? APCAM_GYRO_ENABLED :
                            gyro.result == 3 ? APCAM_GYRO_BUSY :
                            gyro.result == 5 ? APCAM_GYRO_MOVING : APCAM_GYRO_FAILED;
        finish_gyro(c, result, now);
    } else if (now >= c->gyro_next_ms) {
        (void)ca_backend_gyro_command(c->backend, CA_GYRO_CALIBRATION, 0);
        c->gyro_next_ms = now_ms() + 250;
    }
}
#endif

static int command(struct ca_manual_control *c, struct apcam_manual_packet *p)
{
    uint64_t now = now_ms();
    // Local status and media commands require neither a flight controller nor a gimbal lease.
    if (p->action == APCAM_GET_LIVE_STATUS) {
        ca_gimbal_attitude a{};
        p->attitude = {};
        if (ca_backend_gimbal_attitude(c->backend, &a))
            p->attitude = {a.roll_rad, a.pitch_rad, a.yaw_rad, 1};
        p->value = ca_media_zoom(c->media);
        return isfinite(p->value) ? 0 : -EIO;
    }
    if (p->action == APCAM_CAPTURE_PHOTO)
        return ca_media_capture_photo(c->media, ca_media_settings(c->media)->photo_scope) == 0 ? 0 : -(errno ? errno : EIO);
    if (p->action == APCAM_RECORD_START || p->action == APCAM_RECORD_STOP)
        return ca_media_set_recording(c->media, p->action == APCAM_RECORD_START) == 0 ? 0 : -(errno ? errno : EIO);
#if HAVE_SIYI_GYRO
    if (p->action == APCAM_GYRO_TEMPERATURE) {
        const auto &gyro = ca_backend_gyro(c->backend);
        if (gyro.temperature_ms && now - gyro.temperature_ms <= 1500) {
            p->value = gyro.temperature;
            return 0;
        }
        if (!c->temp_request_ms || now - c->temp_request_ms >= 250) {
            c->temp_request_ms = now;
            if (ca_backend_gyro_command(c->backend, CA_IMU_SNAPSHOT, 0) < 0) return -EIO;
        }
        return -EAGAIN;
    }
    if (p->action == APCAM_GYRO_STATUS) {
        memcpy(p->token, c->gyro_run, sizeof(p->token));
        if (c->gyro_phase == ca_manual_control::Restore && c->gyro_result == APCAM_GYRO_RESTORE_FAILED)
            return APCAM_GYRO_RESTORE_FAILED;
        return c->gyro_phase == ca_manual_control::Idle ? c->gyro_result : APCAM_GYRO_RUNNING;
    }
    if (c->gyro_phase != ca_manual_control::Idle) return -EBUSY;
    if (p->action == APCAM_GYRO_CALIBRATE) {
        if (ca_mavlink_server_armed(c->mavlink)) return -EPERM;
        if (c->active || ca_mavlink_server_survey_owns_gimbal(c->mavlink)) return -EBUSY;
        if (token_create(p->token) < 0 || stop_motion(c) < 0) return -EIO;
        ca_mavlink_server_suspend_gimbal(c->mavlink);
        ca_backend_gyro(c->backend).checked_motion = false;
        if (ca_backend_gyro_command(c->backend, CA_GYRO_CALIBRATION, 2) < 0) return -EIO;
        c->active = true;
        memcpy(c->gyro_run, p->token, sizeof(c->gyro_run));
        c->gyro_phase = ca_manual_control::Check;
        c->gyro_deadline_ms = now_ms() + 1500;
        ca_log("gyro calibration requested");
        return APCAM_GYRO_RUNNING;
    }
#endif
    if (ca_mavlink_server_survey_owns_gimbal(c->mavlink) &&
        (p->action == APCAM_MANUAL_ACQUIRE || p->action == APCAM_MANUAL_CENTER ||
         (p->action >= APCAM_MANUAL_LEFT && p->action <= APCAM_MANUAL_DOWN))) return -EBUSY;
    if (p->action == APCAM_MANUAL_ACQUIRE) {
        if (c->active)
            return -EBUSY;
        if (token_create(c->token) < 0)
            return -EIO;
        if (stop_motion(c) < 0)
            return -EIO;
        ca_mavlink_server_suspend_gimbal(c->mavlink);
        c->motion_sequence = 0;
        c->active = true;
        c->expires_ms = now + APCAM_MANUAL_LEASE_MS;
        memcpy(p->token, c->token, sizeof(p->token));
        ca_log("web manual gimbal control acquired");
        return 0;
    }
    if (!c->active || memcmp(c->token, p->token, sizeof(c->token)))
        return -EACCES;
    if (p->action == APCAM_MANUAL_RELEASE) {
        if (stop_motion(c) < 0)
            return -EIO;
        c->active = false;
        memset(c->token, 0, sizeof(c->token));
        ca_log("web manual gimbal control released");
        return 0;
    }
    if (p->action == APCAM_MANUAL_RENEW) {
        c->expires_ms = now + APCAM_MANUAL_LEASE_MS;
        return 0;
    }
    bool pulse = p->action >= APCAM_MANUAL_LEFT && p->action <= APCAM_MANUAL_DOWN;
    if (pulse && (!isfinite(p->value) || p->value < 5 || p->value > 60))
        return -EINVAL;
    if (p->action == APCAM_MANUAL_ZOOM &&
        (!isfinite(p->value) || p->value < 1 || p->value > APCAM_ZOOM_CONTROL_MAX))
        return -EINVAL;
    if (pulse || p->action == APCAM_MANUAL_STOP || p->action == APCAM_MANUAL_CENTER) {
        // Independent HTTP connections may deliver a pulse after pointer-up.
        // A zero sequence preserves older clients for the duration of their lease.
        if (c->motion_sequence && p->sequence <= c->motion_sequence) return 0;
        c->motion_sequence = p->sequence;
    }
    if (p->action == APCAM_MANUAL_STOP) return stop_motion(c) ? -EIO : 0;
    // Optical lens movement can block the control loop. Stop a preceding
    // bounded pan/tilt pulse before entering that operation.
    if (p->action == APCAM_MANUAL_ZOOM && c->stop_ms && stop_motion(c) < 0)
        return -EIO;
    int result;
    c->executing = true;
    if (pulse) {
        float rate = p->value * 0.01745329252f;
        float pitch = p->action == APCAM_MANUAL_UP     ? rate
                      : p->action == APCAM_MANUAL_DOWN ? -rate
                                                       : 0;
        float yaw = p->action == APCAM_MANUAL_RIGHT  ? rate
                    : p->action == APCAM_MANUAL_LEFT ? -rate
                                                     : 0;
        result = ca_backend_set_gimbal_rates(c->backend, pitch, yaw);
        /* Stop even when a transport reports a partially transmitted command. */
        c->stop_ms = now + APCAM_MANUAL_PULSE_MS;
    } else if (p->action == APCAM_MANUAL_CENTER) {
        result = ca_backend_set_gimbal_neutral(c->backend);
        if (!result)
            c->stop_ms = 0;
    } else if (p->action == APCAM_MANUAL_ZOOM) {
        result = ca_backend_set_zoom(c->backend, p->value);
    } else
        result = -1;
    c->executing = false;
    return result ? -EIO : 0;
}
int ca_manual_control_open(struct ca_manual_control *c, struct ca_backend *backend,
                           struct ca_mavlink_server *mavlink)
{
    c->backend = backend;
    c->mavlink = mavlink;
#if HAVE_SIYI_GYRO
    // Before the socket, so the motors recover even if web control cannot start.
    char path[PATH_MAX];
    if (motors_off_path(path) && access(path, F_OK) == 0) {
        ca_log("gyro calibration was interrupted, enabling gimbal motors");
        c->active = true;
        finish_gyro(c, APCAM_GYRO_FAILED, now_ms());
    }
#endif
    c->fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (c->fd < 0)
        return -1;
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (bind(c->fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        getsockname(c->fd, (struct sockaddr *)&address, &length) < 0) {
        close(c->fd);
        c->fd = -1;
        return -1;
    }
    c->port = ntohs(address.sin_port);
    return 0;
}
void ca_manual_control_update(struct ca_manual_control *c)
{
    uint64_t now = now_ms();
#if HAVE_SIYI_GYRO
    if (c->gyro_phase != ca_manual_control::Idle) update_gyro(c, now);
#endif
    if (c->active && c->gyro_phase == ca_manual_control::Idle && now >= c->expires_ms) {
        (void)stop_motion(c);
        c->active = false;
        memset(c->token, 0, sizeof(c->token));
        ca_log("web manual gimbal control expired");
    }
    if (c->stop_ms && now >= c->stop_ms)
        (void)stop_motion(c);
    for (unsigned i = 0; c->fd >= 0 && i < 16; i++) {
        uint8_t data[sizeof(struct apcam_manual_packet) + 1];
        struct sockaddr_in peer;
        socklen_t length = sizeof(peer);
        ssize_t n = recvfrom(c->fd, data, sizeof(data), 0, (struct sockaddr *)&peer, &length);
        if (n < 0)
            break;
        if (n != sizeof(struct apcam_manual_packet) ||
            peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
            continue;
        struct apcam_manual_packet packet;
        memcpy(&packet, data, sizeof(packet));
        if (packet.magic != APCAM_MANUAL_MAGIC)
            continue;
        packet.result = command(c, &packet);
        (void)sendto(c->fd, &packet, sizeof(packet), 0, (struct sockaddr *)&peer, length);
    }
}
void ca_manual_control_close(struct ca_manual_control *c)
{
#if HAVE_SIYI_GYRO
    if (c->gyro_phase >= ca_manual_control::Settle) {
        // Unacknowledged, so leave the marker for the next start to confirm.
        for (unsigned i = 0; i < 3; i++)
            (void)ca_backend_gyro_command(c->backend, CA_GIMBAL_DRIVE, 1);
    }
#endif
    if (c->active || c->stop_ms)
        (void)stop_motion(c);
    c->active = false;
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}
