// Standalone web entry point for the stock C13 media and sensor services.
#include "../APC_HTTPRequest.h"
#include "../APC_HTTPResponse.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr char page[] = R"HTML(<!doctype html><html lang="en"><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>C13 sensors</title>
<style>body{font:1rem system-ui;max-width:44rem;margin:2rem auto;padding:0 1rem}img{display:block;max-width:100%;margin:1rem 0}button{padding:.6rem}</style>
<h1>SkyDroid C13</h1><h2>Thermal image</h2><button id=capture>Capture frame</button>
<p role=status id=imageStatus></p><img hidden id=frame alt="Thermal camera image">
<h2>Frame temperatures</h2><button id=readTemps>Read temperatures</button>
<p role=status id=temps></p><h2>Laser rangefinder</h2><button id=measure>Measure distance</button>
<p role=status id=distance></p><script src="/sensors.js"></script></html>)HTML";

static constexpr char script[] = R"JS(
const csrf = document.currentScript.dataset.csrf || '';
const el = id => document.getElementById(id);
if (el('capture')) el('capture').onclick = () => {
    const image = el('frame');
    el('capture').disabled = true;
    image.hidden = true;
    el('imageStatus').textContent = 'Capturing…';
    image.onload = () => {
        image.hidden = false;
        el('capture').disabled = false;
        el('imageStatus').textContent = '';
    };
    image.onerror = () => {
        el('capture').disabled = false;
        el('imageStatus').textContent = 'Thermal capture failed.';
    };
    image.src = '/thermal.png?t=' + Date.now();
};
el('readTemps').onclick = async () => {
    el('readTemps').disabled = true;
    el('temps').textContent = 'Reading…';
    try {
        const response = await fetch('/temperatures');
        if (!response.ok) throw Error();
        const t = await response.json();
        el('temps').textContent = 'Minimum ' + t.minimum_c.toFixed(2) + ' °C · Maximum ' + t.maximum_c.toFixed(2) + ' °C';
    } catch {
        el('temps').textContent = 'Frame temperatures unavailable.';
    } finally {
        el('readTemps').disabled = false;
    }
};
if (el('measure')) el('measure').onclick = async () => {
    el('measure').disabled = true;
    el('distance').textContent = 'Measuring…';
    try {
        const response = await fetch('/range', {method:'POST', headers:{'X-C13-Measure':'1','X-CSRF-Token':csrf}});
        if (!response.ok) throw Error();
        const {distance_m} = await response.json();
        el('distance').textContent = distance_m === null ? 'No distance in range.' : distance_m.toFixed(1) + ' m';
    } catch {
        el('distance').textContent = 'Rangefinder unavailable.';
    } finally {
        el('measure').disabled = false;
    }
};
)JS";

static uint8_t checksum(const char *data, size_t count)
{
    uint8_t sum = 0;
    while (count--) sum += *data++;
    return sum;
}

static bool measure(const sockaddr_in &sensor, unsigned &dm)
{
    char packet[32] = "#TPUD2rSLR00";
    snprintf(packet + 12, sizeof(packet) - 12, "%02X", checksum(packet, 12));
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    timeval timeout = {3, 0};
    ssize_t len = -1;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        connect(fd, reinterpret_cast<const sockaddr *>(&sensor), sizeof(sensor)) == 0 &&
        send(fd, packet, 14, 0) == 14) {
        len = recv(fd, packet, sizeof(packet), 0);
    }
    close(fd);
    if (len != 16 || memcmp(packet, "#TPDU2rSLR", 10) != 0) return false;
    for (unsigned i = 10; i < 16; ++i)
        if (!isxdigit(static_cast<unsigned char>(packet[i]))) return false;
    packet[16] = 0;
    if (strtoul(packet + 14, nullptr, 16) != checksum(packet, 14)) return false;
    packet[14] = 0;
    dm = strtoul(packet + 10, nullptr, 16);
    return true;
}

static bool run_helper(const char *const args[], size_t limit, APC_StringBuffer &out)
{
    int pipe_fd[2];
    if (pipe2(pipe_fd, O_CLOEXEC) != 0) return false;
    pid_t child = fork();
    if (child == 0) {
        if (dup2(pipe_fd[1], STDOUT_FILENO) < 0) _exit(1);
        alarm(12);
        execv(args[0], const_cast<char *const *>(args));
        _exit(1);
    }
    close(pipe_fd[1]);
    char chunk[8192];
    ssize_t n;
    while ((n = read(pipe_fd[0], chunk, sizeof(chunk))) != 0) {
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || out.size() + size_t(n) > limit || !out.append_n(chunk, n)) break;
    }
    close(pipe_fd[0]);
    if (child < 0) return false;
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return false;
    return n == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && out.size() > 0;
}

static void serve(int fd, const sockaddr_in &sensor, const char *frame_helper, const char *temperatures)
{
    APC_HTTPRequest req;
    APC_HTTPResponse res(fd, "C13");
    const int err = req.receive(fd);
    if (err) {
        res.send(400, "Bad Request", "text/plain", nullptr, 0, nullptr);
    } else if (!strcmp(req.method, "GET") && !strcmp(req.path, "/")) {
        res.send(200, "OK", "text/html; charset=utf-8", page, sizeof(page)-1, nullptr);
    } else if (!strcmp(req.method, "GET") && !strcmp(req.path, "/sensors.js")) {
        res.send(200, "OK", "text/javascript", script, sizeof(script)-1, nullptr);
    } else if (!strcmp(req.method, "GET") && !strcmp(req.path, "/thermal.png")) {
        APC_StringBuffer image;
        const char *args[] = {frame_helper, "png", nullptr};
        if (run_helper(args, 1024 * 1024, image) && image.size() >= 8 &&
            !memcmp(image.data(), "\x89PNG\r\n\x1a\n", 8))
            res.send(200, "OK", "image/png", image.data(), image.size(), nullptr);
        else
            res.send(503, "Service Unavailable", "text/plain", nullptr, 0, nullptr);
    } else if (!strcmp(req.method, "GET") && !strcmp(req.path, "/temperatures")) {
        APC_StringBuffer result;
        const char *args[] = {temperatures, nullptr};
        if (temperatures && run_helper(args, 512, result))
            res.send(200, "OK", "application/json", result.data(), result.size(), nullptr);
        else
            res.send(503, "Service Unavailable", "text/plain", nullptr, 0, nullptr);
    } else if (!strcmp(req.method, "POST") && !strcmp(req.path, "/range")) {
        char header[8], json[64];
        unsigned dm;
        if (!req.header("X-C13-Measure", header, sizeof(header)) || strcmp(header, "1")) {
            res.send(403, "Forbidden", "text/plain", nullptr, 0, nullptr);
        } else if (!measure(sensor, dm)) {
            res.send(503, "Service Unavailable", "text/plain", nullptr, 0, nullptr);
        } else {
            if (dm >= 50 && dm <= 10000)
                snprintf(json, sizeof(json), "{\"distance_m\":%u.%u}", dm/10, dm%10);
            else
                strcpy(json, "{\"distance_m\":null}");
            res.send(200, "OK", "application/json", json, strlen(json), nullptr);
        }
    } else {
        res.send(404, "Not Found", "text/plain", nullptr, 0, nullptr);
    }
}

int main(int argc, char **argv)
{
    sockaddr_in listen_at{}, sensor{};
    listen_at.sin_family = sensor.sin_family = AF_INET;
    sensor.sin_port = htons(5000);
    char *end;
    long port = (argc == 5 || argc == 6) ? strtol(argv[2], &end, 10) : 0;
    if (port < 1 || port > 65535 || *end ||
        inet_pton(AF_INET, argv[1], &listen_at.sin_addr) != 1 ||
        inet_pton(AF_INET, argv[3], &sensor.sin_addr) != 1 || access(argv[4], X_OK)) {
        fprintf(stderr, "usage: c13-sensor-web BIND_IPV4 PORT CAMERA_IPV4 FRAME_HELPER [TEMPERATURE_HELPER]\n");
        return 2;
    }
    listen_at.sin_port = htons(port);
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), reuse = 1;
    if (listener < 0 || setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(listener, reinterpret_cast<sockaddr *>(&listen_at), sizeof(listen_at)) ||
        listen(listener, 8)) { perror("listener"); return 1; }
    for (;;) {
        int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0 && errno == EINTR) continue;
        if (fd < 0) { perror("accept"); return 1; }
        timeval timeout = {4, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        serve(fd, sensor, argv[4], argv[5]);
        close(fd);
    }
}
