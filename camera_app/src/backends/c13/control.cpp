// C13 private Topotek UART. GAC and GAM use signed centidegrees in yaw, pitch
// (positive up), roll order. Wire yaw is positive left. Only fresh, checksummed GAC establishes a device.
#include "camera_app/backend.h"
#include "camera_app/binlog.h"
#include "camera_app/udp_transport.h"
#include "apcam/gimbal_transform.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/file.h>
#include <termios.h>
#include <time.h>

namespace {
constexpr float rad = 0.01745329252f;
constexpr unsigned fresh_ms = 300;
uint64_t now_ms()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}
unsigned checksum(const char *frame, unsigned count)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < count; ++i) sum += uint8_t(frame[i]);
    return sum & 255;
}
int hex(const char *p, unsigned length)
{
    int value = 0;
    for (unsigned i = 0; i < length; ++i) {
        if (p[i] >= '0' && p[i] <= '9') value = value * 16 + p[i] - '0';
        else if (p[i] >= 'A' && p[i] <= 'F') value = value * 16 + p[i] - 'A' + 10;
        else return -1;
    }
    return value;
}
float clamp(float x, float lo, float hi) { return fminf(hi, fmaxf(lo, x)); }
int unsupported() { errno = ENOTSUP; return -1; }
}

struct ca_backend {
    ca_backend_config config{};
    int fd{-1};
    uint64_t retry{}, subscribe{}, rate_until{}, last_step{}, last_poll{};
    float pitch_rate{}, yaw_rate{};
    ca_gimbal_attitude pose{};
    char rx[24]{};
    unsigned used{};
    bool stop_pending{};
};

static int open_link(const char *device)
{
    if (!strncmp(device, "udp://", 6)) return ca_open_udp_transport(device);
    int fd = open(device, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return -1;
    termios t{};
    if (!flock(fd, LOCK_EX | LOCK_NB) && !tcgetattr(fd, &t)) {
        cfmakeraw(&t);
        t.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS | CSIZE);
        t.c_cflag |= CS8 | CLOCAL | CREAD;
        if (!cfsetispeed(&t, B57600) && !cfsetospeed(&t, B57600) && !tcsetattr(fd, TCSAFLUSH, &t)) return fd;
    }
    close(fd);
    return -1;
}

static int send_frame(ca_backend *b, const char *command, const char *data)
{
    char frame[32];
    int n = snprintf(frame, sizeof(frame), "#TPUG%Xw%s%s", unsigned(strlen(data)), command, data);
    // Guard the checksum append: snprintf needs room for two digits and a NUL.
    if (n < 0 || (size_t)n + 3 > sizeof(frame)) { errno = EMSGSIZE; return -1; }
    snprintf(frame + n, sizeof(frame) - n, "%02X", checksum(frame, n));
    ssize_t count;
    do { count = write(b->fd, frame, n + 2); } while (count < 0 && errno == EINTR);
    if (count == n + 2) return 0;
    // A subsequent '#' resynchronizes the MCU after a short nonblocking write.
    if (count >= 0) errno = EIO;
    return -1;
}

int ca_backend_open(ca_backend **out, const ca_backend_config *config)
{
    if (!out || !config || !config->name || strcmp(config->name, "c13")) {
        errno = EINVAL;
        return -1;
    }
    if (config->inverted_set &&
        config->inverted_set(config->inverted_opaque, config->orientation == CA_MOUNT_INVERTED) < 0)
        return -1;
    *out = new (std::nothrow) ca_backend{};
    if (!*out) return -1;
    (*out)->config = *config;
    if (!(*out)->config.uart_device) (*out)->config.uart_device = "/dev/ttyS4";
    return 0;
}
static bool fresh_pose(const ca_backend *b)
{
    return b && b->pose.timestamp_ms && now_ms() - b->pose.timestamp_ms <= fresh_ms;
}
bool ca_backend_has_gimbal(const ca_backend *b)
{
    // A synchronous still capture can briefly delay UART servicing. Allow
    // discovery to persist across it, but require fresh feedback for motion.
    return b && b->pose.timestamp_ms && now_ms() - b->pose.timestamp_ms <= 3000;
}
bool ca_backend_gimbal_attitude(const ca_backend *b, ca_gimbal_attitude *pose)
{
    if (!pose || !fresh_pose(b)) return false;
    *pose = b->pose;
    return true;
}

static void receive_byte(ca_backend *b, char c)
{
    if (c == '#') b->used = 0;
    else if (!b->used) return;
    b->rx[b->used++] = c;
    if (b->used != sizeof(b->rx)) return;
    b->used = 0;
    if (memcmp(b->rx, "#tpUGCrGAC", 10) || hex(b->rx + 22, 2) != int(checksum(b->rx, 22))) return;
    int yaw = hex(b->rx + 10, 4), pitch = hex(b->rx + 14, 4), roll = hex(b->rx + 18, 4);
    if (yaw < 0 || pitch < 0 || roll < 0) return;
    if (!fresh_pose(b) && b->rate_until) {
        b->rate_until = 0;
        b->stop_pending = true;
    }
    const float wire[3] = {int16_t(roll) * .01f, int16_t(pitch) * .01f, int16_t(yaw) * .01f};
    float pose[3];
    apcam_transform(&apcam_private_feedback[b->config.orientation == CA_MOUNT_INVERTED], wire, pose, false);
    b->pose = {pose[0] * rad, pose[1] * rad, pose[2] * rad,
               NAN, NAN, NAN, now_ms()};
    ca_binlog_feedback(&b->pose);
}

static int send_angles(ca_backend *b, float pitch, float yaw)
{
    char data[13];
    pitch = clamp(pitch, APCAM_GIMBAL_PITCH_MIN, APCAM_GIMBAL_PITCH_MAX);
    yaw = clamp(yaw, APCAM_GIMBAL_YAW_MIN, APCAM_GIMBAL_YAW_MAX);
    const float pose[3] = {0, pitch, yaw};
    float wire[3];
    apcam_transform(&apcam_angle_command[b->config.orientation == CA_MOUNT_INVERTED], pose, wire, false);
    snprintf(data, sizeof(data), "%04X10%04X10", unsigned(uint16_t(lroundf(wire[2] * 100))),
             unsigned(uint16_t(lroundf(wire[1] * 100))));
    return send_frame(b, "GAM", data);
}
int ca_backend_set_gimbal_angles(ca_backend *b, float pitch, float yaw)
{
    if (!std::isfinite(pitch) || !std::isfinite(yaw)) { errno = EINVAL; return -1; }
    if (!fresh_pose(b)) { errno = EAGAIN; return -1; }
    if (b->rate_until || b->stop_pending) {
        b->rate_until = 0;
        b->stop_pending = send_frame(b, "GSM", "0000") < 0;
        if (b->stop_pending) return -1;
    }
    int rc = send_angles(b, pitch / rad, yaw / rad);
    if (!rc) b->stop_pending = false;
    return rc;
}
// Reserve stopping distance for feedback age, the next refresh and MCU coast.
static float joint_rate(float rate, float angle_deg, float low, float high)
{
    constexpr float stop_seconds = 0.6f;
    float negative_limit = fmaxf(-APCAM_GIMBAL_RATE_MAX, fminf(0, (low - angle_deg) / stop_seconds));
    float positive_limit = fminf(APCAM_GIMBAL_RATE_MAX, fmaxf(0, (high - angle_deg) / stop_seconds));
    return clamp(rate, negative_limit, positive_limit);
}

static int send_rates(ca_backend *b)
{
    const float rates[] = {0,
        joint_rate(b->pitch_rate, b->pose.pitch_rad / rad, APCAM_GIMBAL_PITCH_MIN, APCAM_GIMBAL_PITCH_MAX),
        joint_rate(b->yaw_rate, b->pose.yaw_rad / rad, APCAM_GIMBAL_YAW_MIN, APCAM_GIMBAL_YAW_MAX)};
    float wire[3];
    apcam_transform(&apcam_rate_command[b->config.orientation == CA_MOUNT_INVERTED], rates, wire, true);
    // Bench measurements at wire demands 16 and 32, in degrees/s per count.
    constexpr float yaw_scale = 0.53f, pitch_scale = 0.49f;
    char data[5];
    snprintf(data, sizeof(data), "%02X%02X", unsigned(uint8_t(lroundf(clamp(wire[2] / yaw_scale, -32, 32)))),
             unsigned(uint8_t(lroundf(clamp(wire[1] / pitch_scale, -32, 32)))));
    b->last_step = now_ms();
    return send_frame(b, "GSM", data);
}

int ca_backend_set_gimbal_rates(ca_backend *b, float pitch, float yaw)
{
    if (!b || !std::isfinite(pitch) || !std::isfinite(yaw)) { errno = EINVAL; return -1; }
    if ((!pitch && !yaw) || !fresh_pose(b)) {
        b->rate_until = 0;
        // A stop owed to a disconnected link stays pending until it reopens.
        if (b->fd >= 0) b->stop_pending = send_frame(b, "GSM", "0000") < 0;
        if (pitch || yaw) { errno = EAGAIN; return -1; }
        return b->fd >= 0 && b->stop_pending ? -1 : 0;
    }
    b->pitch_rate = pitch / rad;
    b->yaw_rate = yaw / rad;
    b->rate_until = now_ms() + 300;
    if (send_rates(b) < 0) {
        b->rate_until = 0;
        b->stop_pending = true;
        return -1;
    }
    b->stop_pending = false;
    return 0;
}

// A photo blocks the loop that expires a rate command, so stop it first.
int ca_backend_prepare_photo(ca_backend *b)
{
    if (!b) { errno = EINVAL; return -1; }
    if (!b->rate_until && !b->stop_pending) return 0;
    // A stop owed to a dropped link cannot be sent yet.
    if (b->fd < 0) { errno = EAGAIN; return -1; }
    return ca_backend_set_gimbal_rates(b, 0, 0);
}

void ca_backend_periodic(ca_backend *b)
{
    const uint64_t now = now_ms();
    if (b->fd < 0) {
        if (!b->config.uart_device || !*b->config.uart_device || now < b->retry) return;
        b->retry = now + 1000;
        b->fd = open_link(b->config.uart_device);
        if (b->fd < 0) return;
    }
    char bytes[256];
    if (b->last_poll && now - b->last_poll > fresh_ms) {
        // Bytes buffered during blocking media I/O have no sample timestamps.
        // Discard them before assigning a receive timestamp to the next sample.
        if (strncmp(b->config.uart_device, "udp://", 6) == 0) {
            for (unsigned i = 0; i < 256 && read(b->fd, bytes, sizeof(bytes)) > 0; ++i) {}
        } else {
            tcflush(b->fd, TCIFLUSH);
        }
        b->used = 0;
        if (b->rate_until) b->stop_pending = true;
        b->rate_until = 0;
    }
    b->last_poll = now;
    ssize_t n = read(b->fd, bytes, sizeof(bytes));
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close(b->fd);
        b->fd = -1;
        b->pose = {};
        b->used = 0;
        if (b->rate_until) b->stop_pending = true;
        b->rate_until = 0;
        b->subscribe = 0;
        return;
    }
    for (ssize_t i = 0; i < n; ++i) receive_byte(b, bytes[i]);
    bool fresh = fresh_pose(b);
    if (b->rate_until && (!fresh || now >= b->rate_until)) {
        b->rate_until = 0;
        b->stop_pending = true;
    }
    if (b->stop_pending) b->stop_pending = send_frame(b, "GSM", "0000") < 0;
    if (!fresh && now >= b->subscribe) {
        send_frame(b, "GAA", "14");
        b->subscribe = now + 500;
    }
    if (b->rate_until && now - b->last_step >= 50 && send_rates(b) < 0) {
        b->rate_until = 0;
        b->stop_pending = true;
    }
}

int ca_backend_fd(const ca_backend *) { return -1; } // Optional link is serviced independently of media.
int ca_backend_handle_fd(ca_backend *) { return 0; }
int ca_backend_request_gimbal_attitude(ca_backend *b) { return fresh_pose(b) ? 0 : -1; }
int ca_backend_handle_siyi(ca_backend *, const uint8_t *, size_t) { return unsupported(); }
int ca_backend_handle_private(ca_backend *, const ca_private_frame *) { return unsupported(); }
int ca_backend_write_external_uart(ca_backend *, const uint8_t *, size_t) { return unsupported(); }
int ca_backend_set_zoom(ca_backend *b, float ratio)
{
    return b && b->config.zoom_set ? b->config.zoom_set(b->config.zoom_opaque, ratio) : unsupported();
}
int ca_backend_set_zoom_rate(ca_backend *, float) { return unsupported(); }
int ca_backend_set_gimbal_neutral(ca_backend *b) { return ca_backend_set_gimbal_angles(b, 0, 0); }
bool ca_backend_recording(const ca_backend *b)
{
    return b && b->config.recording_get && b->config.recording_get(b->config.recording_opaque);
}
const char *ca_backend_name(const ca_backend *) { return "c13"; }
void ca_backend_close(ca_backend *b)
{
    if (b && b->fd >= 0) {
        send_frame(b, "GSM", "0000");
        send_frame(b, "GAA", "00");
        close(b->fd);
    }
    delete b;
}
