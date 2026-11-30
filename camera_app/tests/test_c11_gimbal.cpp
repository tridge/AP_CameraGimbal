// Exercise the production serial path and wire values independently of the simulator.
#include "camera_app/backend.h"
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

void ca_binlog_feedback(const ca_gimbal_attitude *) {}

static void expect(int master, const char *frame)
{
    pollfd p{master, POLLIN, 0};
    char bytes[64];
    assert(poll(&p, 1, 500) == 1);
    ssize_t n = read(master, bytes, sizeof(bytes));
    assert(n == ssize_t(strlen(frame)) && !memcmp(bytes, frame, n));
}

int main()
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    ca_backend_config config{};
    config.name = "c11";
    config.uart_device = ptsname(master);
    ca_backend *backend{};
    assert(ca_backend_open(&backend, &config) == 0);
    ca_backend_periodic(backend);
    expect(master, "#TPUG2wGAA143A");
    assert(!ca_backend_has_gimbal(backend));

    auto feed = [&](const char *data) {
        assert(write(master, data, strlen(data)) == ssize_t(strlen(data)));
        ca_backend_periodic(backend);
    };
    feed("noise#tpUGCrGAC0064FF38012C00");
    assert(!ca_backend_has_gimbal(backend));
    feed("#tpUGCrGAC0064");
    assert(!ca_backend_has_gimbal(backend));
    feed("FF38012CBA");
    ca_gimbal_attitude a;
    assert(ca_backend_gimbal_attitude(backend, &a));
    assert(fabsf(a.yaw_rad + .0174533f) < .00001f);
    assert(fabsf(a.pitch_rad + .0349066f) < .00001f);
    assert(fabsf(a.roll_rad - .0523599f) < .00001f);
    assert(ca_backend_set_gimbal_angles(backend, -2, -2) == 0);
    expect(master, "#TPUGCwGAM232810DCD81086");
    assert(ca_backend_set_gimbal_angles(backend, 2, 2) == 0);
    expect(master, "#TPUGCwGAMDCD81003E81097");
    usleep(350000);
    assert(ca_backend_has_gimbal(backend));
    assert(!ca_backend_gimbal_attitude(backend, &a));
    assert(ca_backend_set_gimbal_rates(backend, 1, 0) < 0);
    // A stop must still reach a gimbal whose feedback went stale mid-move.
    assert(ca_backend_set_gimbal_rates(backend, 0, 0) == 0);
    expect(master, "#TPUG4wGSM0000B5");
    feed("#tpUGCrGAC0064FF38012CBA"); // queued while service was stalled
    assert(!ca_backend_gimbal_attitude(backend, &a));
    feed("#tpUGCrGAC0064FF38012CBA");
    assert(ca_backend_gimbal_attitude(backend, &a));
    ca_backend_close(backend);
    close(master);
}
