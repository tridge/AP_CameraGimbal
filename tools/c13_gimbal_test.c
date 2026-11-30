// Bench test for the SkyDroid C13. Build with arm-linux-gcc -O2 -o c13_gimbal_test c13_gimbal_test.c
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

struct pose { int yaw, pitch, roll; }; // centidegrees
static int uart;
static volatile sig_atomic_t interrupted;

static void stop(int sig) { interrupted = sig; }

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static unsigned checksum(const char *p, size_t n)
{
    unsigned sum = 0;
    while (n--) sum += (unsigned char)*p++;
    return sum & 255;
}

static bool send_cmd(const char *cmd, const char *payload)
{
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "#TPUG%Xw%s%s", (unsigned)strlen(payload), cmd, payload);
    snprintf(buf + n, sizeof(buf) - n, "%02X", checksum(buf, n));
    for (int i = 0; i < n + 2;) {
        ssize_t k = write(uart, buf + i, n + 2 - i);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { perror("UART write"); return false; }
        i += k;
    }
    return true;
}

// Accumulate a frame across poll/read boundaries, resynchronizing on '#'.
static bool feedback(struct pose *p, int64_t deadline)
{
    static char buf[25];
    static size_t used;
    while (!interrupted) {
        int remaining = (int)(deadline - now_ms());
        if (remaining <= 0) return false;
        struct pollfd fd = { .fd = uart, .events = POLLIN };
        int rc = poll(&fd, 1, remaining);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(fd.revents & POLLIN)) return false;
        char c;
        if (read(uart, &c, 1) != 1) return false;
        if (c == '#') used = 0;
        if (used == 0 && c != '#') continue;
        buf[used++] = c;
        if (used < 24) continue;
        used = 0;
        if (memcmp(buf, "#tpUGCrGAC", 10) || strspn(buf + 10, "0123456789ABCDEF") != 14) continue;
        if (strtoul(buf + 22, NULL, 16) != checksum(buf, 22)) continue;
        buf[22] = 0;
        p->roll = (int16_t)strtoul(buf + 18, NULL, 16);
        buf[18] = 0;
        p->pitch = (int16_t)strtoul(buf + 14, NULL, 16);
        buf[14] = 0;
        p->yaw = (int16_t)strtoul(buf + 10, NULL, 16);
        return true;
    }
    return false;
}

static struct pose zero_readback;
static bool set_angle(struct pose wire)
{
    char data[13];
    snprintf(data, sizeof(data), "%04X10%04X10", (unsigned)(uint16_t)wire.yaw,
             (unsigned)(uint16_t)wire.pitch);
    return send_cmd("GAM", data);
}

static bool measure_reference(void)
{
    if (!set_angle((struct pose){0})) return false;
    struct pose p;
    int64_t start = now_ms();
    int count = 0, yaw = 0, pitch = 0;
    int min_y = 100000, max_y = -100000, min_p = 100000, max_p = -100000;
    while (feedback(&p, start+2300)) {
        if (now_ms()-start < 1700) continue;
        if (p.yaw < min_y) min_y = p.yaw;
        if (p.yaw > max_y) max_y = p.yaw;
        if (p.pitch < min_p) min_p = p.pitch;
        if (p.pitch > max_p) max_p = p.pitch;
        yaw+=p.yaw; pitch+=p.pitch; count++;
    }
    if (count < 5 || max_y-min_y > 60 || max_p-min_p > 60) return false;
    zero_readback = (struct pose){.yaw=yaw/count, .pitch=pitch/count};
    printf("GAM zero measured %.2f %.2f over %d samples\n",zero_readback.yaw*.01,zero_readback.pitch*.01,count);
    return abs(zero_readback.yaw)<1000 && abs(zero_readback.pitch)<1000;
}

static bool angle(struct pose target, const char *label)
{
    struct pose wire={.yaw=target.yaw-zero_readback.yaw,.pitch=target.pitch-zero_readback.pitch};
    if (!set_angle(wire)) return false;
    int64_t end = now_ms() + 5000;
    struct pose p = {0};
    unsigned consecutive = 0, samples = 0;
    while (feedback(&p, end)) {
        samples++;
        if (abs(p.yaw - target.yaw) <= 150 && abs(p.pitch - target.pitch) <= 150) {
            if (++consecutive == 4) break;
        } else consecutive = 0;
    }
    printf("%s target %.2f %.2f measured %.2f %.2f samples %u %s\n", label,
           target.yaw * .01, target.pitch * .01, p.yaw * .01, p.pitch * .01,
           samples, consecutive == 4 ? "PASS" : "FAIL");
    return consecutive == 4;
}

static bool rate(struct pose start, int yaw_demand, int pitch)
{
    // On the C13 a positive wire yaw rate decreases GAC yaw.
    int yaw = -yaw_demand;
    char data[5];
    snprintf(data, sizeof(data), "%02X%02X", (unsigned)(uint8_t)yaw, (unsigned)(uint8_t)pitch);
    int64_t begin = now_ms(), end = begin + 1000;
    struct pose p = start;
    unsigned samples = 0;
    while (!interrupted && now_ms() < end) {
        if (!send_cmd("GSM", data)) break;
        int64_t next = now_ms() + 100;
        if (next > end) next = end;
        struct pose fresh;
        while (feedback(&fresh, next)) {
            p = fresh;
            samples++;
        }
        if (abs(p.yaw - start.yaw) > 1500 || abs(p.pitch - start.pitch) > 1500) break;
    }
    bool stopped = send_cmd("GSM", "0000");
    int dy = p.yaw - start.yaw, dp = p.pitch - start.pitch;
    bool ok = stopped && !interrupted && samples >= 5 &&
        (yaw ? dy * (yaw_demand > 0 ? 1 : -1) > 150 && abs(dp) < 250 :
               dp * (pitch > 0 ? 1 : -1) > 150 && abs(dy) < 250);
    printf("rate %d %d delta %.2f %.2f elapsed %lld ms samples %u %s\n",
           yaw, pitch, dy * .01, dp * .01, (long long)(now_ms()-begin), samples, ok ? "PASS" : "FAIL");
    return ok;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 3 || (argc == 3 && strcmp(argv[2], "motion"))) {
        fprintf(stderr, "usage: %s [uart [motion]]\n", argv[0]);
        return 2;
    }
    uart = open(argc > 1 ? argv[1] : "/dev/ttyS4", O_RDWR | O_NOCTTY);
    if (uart < 0) { perror("open"); return 1; }
    // The camera app holds this lock while it owns the gimbal.
    if (flock(uart, LOCK_EX | LOCK_NB)) { perror("gimbal UART in use"); return 1; }
    struct termios saved, t;
    if (tcgetattr(uart, &saved)) { perror("tcgetattr"); return 1; }
    t = saved;
    cfmakeraw(&t);
    t.c_cflag &= ~(CSTOPB | CRTSCTS);
    t.c_cflag |= CLOCAL | CREAD;
    cfsetispeed(&t, B57600);
    cfsetospeed(&t, B57600);
    if (tcsetattr(uart, TCSAFLUSH, &t)) { perror("tcsetattr"); return 1; }
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    struct pose origin, p;
    // Observe the existing telemetry cadence so the stock reader can resume it.
    int count = 0;
    int64_t first = 0, last = 0, until = now_ms() + 2200;
    while (feedback(&p, until)) {
        last = now_ms();
        if (!count++) first = last;
    }
    int hz = count >= 2 && last > first ? (int)((1000*(count-1)+(last-first)/2)/(last-first)) : count;
    if (hz > 255) hz = 255;
    char restore_rate[3];
    snprintf(restore_rate, sizeof(restore_rate), "%02X", (unsigned)hz & 255);
    printf("prior telemetry samples=%d estimated Hz=%d\n", count, hz);
    bool ok = send_cmd("GAA", "14") && feedback(&origin, now_ms()+3000);
    if (!ok) puts("FAIL no valid attitude");
    if (ok) printf("initial yaw %.2f pitch %.2f roll %.2f\n", origin.yaw*.01, origin.pitch*.01, origin.roll*.01);
    if (ok && (abs(origin.yaw)>9000 || abs(origin.pitch)>9000)) {
        puts("FAIL initial pose outside command range");
        ok = false;
    }
    if (ok && argc >= 3 && !strcmp(argv[2], "motion")) {
        struct pose target = origin;
        int sy = origin.yaw > 0 ? -1 : 1, sp = origin.pitch < -3000 ? 1 : -1;
        target.yaw += sy*800;
        target.pitch += sp*800;
        if (abs(origin.yaw)>2000 || abs(origin.pitch)>2000) {
            puts("Reference measurement requires a near-centre starting pose");
            ok = false;
        } else if (!measure_reference()) {
            puts("FAIL unstable zero reference"); ok = false;
        } else ok = angle(target, "angle");
        // Start rate trials below level so both pitch directions have room.
        struct pose rate_start = origin;
        rate_start.pitch = zero_readback.pitch - 1500;
        for (int axis = 0; ok && axis < 4 && !interrupted; axis++) {
            bool ready = angle(rate_start, "rate start") && feedback(&p, now_ms()+500);
            if (!ready) { ok = false; break; }
            int direction = axis < 2 ? 1 : -1;
            bool yaw_axis = (axis % 2 == 0);
            if (!rate(p, yaw_axis ? direction*sy*24 : 0, yaw_axis ? 0 : direction*sp*24)) ok = false;
        }
        if (!send_cmd("GSM", "0000")) ok = false;
        if (abs(origin.yaw)<=2000 && abs(origin.pitch)<=2000 &&
            !angle(origin, "restore")) ok = false;
    }
    // Leave the stock process its previous feedback subscription after handoff.
    if (!send_cmd("GAA", restore_rate)) ok = false;
    tcdrain(uart);
    tcsetattr(uart, TCSANOW, &saved);
    close(uart);
    return ok ? 0 : 1;
}
