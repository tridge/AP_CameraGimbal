// Host test support for the protocol layer.
#pragma once

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../protocols/link.h"

namespace Protocol_Test {

using namespace Gimbal::Protocol;

extern unsigned failures;
extern unsigned checks;

inline void check(bool pass, const char *text, const char *file, int line)
{
    checks++;
    if (!pass) {
        failures++;
        printf("FAIL %s:%d: %s\n", file, line, text);
    }
}
#define CHECK(condition) Protocol_Test::check((condition), #condition, __FILE__, __LINE__)

inline bool close_to(double a, double b, double tolerance) { return fabs(a - b) <= tolerance; }

struct Bytes {
    uint8_t data[16384];
    size_t size;
    template <size_t N> bool is(const uint8_t (&expected)[N]) const
    {
        const bool same = size == N && memcmp(data, expected, N) == 0;
        if (!same) {
            printf("  got %zu bytes:", size);
            for (size_t i = 0; i < size && i < 64; i++) {
                printf(" %02x", data[i]);
            }
            printf("\n");
        }
        return same;
    }
    bool none() const { return size == 0; }
};

inline double rad(double degrees) { return degrees * M_PI / 180.0; }

// A link with its own clock, a fresh pose and silent telemetry unless asked for.
struct Rig {
    Link link;
    Status status{};
    uint64_t now_us = 1000000;
    bool fresh = true;

    explicit Rig(Mounting mounting = Mounting::UPRIGHT, const Config &config = Config{}) : link(at_once(config))
    {
        status.pose_valid = true;
        status.mounting = mounting;
        status.motion_mode = 2;
        status.angle_rad[PITCH_AXIS] = static_cast<float>(rad(-34));
        status.angle_rad[YAW_AXIS] = static_cast<float>(rad(12));
        status.pose_us = now_us;
        link.update(now_us, status);
    }
    // Most tests are not about the wait for other autopilots.
    static Config at_once(Config config)
    {
        config.listen_us = 0;
        return config;
    }
    void camera(const uint8_t *data, size_t size)
    {
        for (size_t i = 0; i < size; i++) {
            link.receive_camera(data[i], now_us);
        }
    }
    void external(const uint8_t *data, size_t size)
    {
        for (size_t i = 0; i < size; i++) {
            link.receive_external(data[i], now_us);
        }
    }
    template <size_t N> void camera(const uint8_t (&data)[N]) { camera(data, N); }
    template <size_t N> void external(const uint8_t (&data)[N]) { external(data, N); }

    void advance(uint32_t us)
    {
        for (uint32_t done = 0; done < us;) {
            const uint32_t step = us - done < 1000 ? us - done : 1000;
            done += step;
            now_us += step;
            if (fresh) {
                status.pose_us = now_us;
            }
            link.update(now_us, status);
        }
    }

    // The next real motion request, ignoring signs of life.
    bool motion(Motion_Command &out)
    {
        while (link.take_command(now_us, out)) {
            if (out.motion != Motion::KEEP_ALIVE) {
                return true;
            }
        }
        return false;
    }
    bool still()
    {
        Motion_Command command;
        return !motion(command);
    }

    // Everything the link would send over the next time_us. The periodic 6B/60 status is
    // left out, and the other private frames are renumbered from 1 to match the vectors.
    // test_linux_pair.cpp covers the status, test_sequence() the numbers.
    Bytes &drain(bool to_camera, uint32_t time_us = 200000)
    {
        static Bytes out;
        raw(to_camera, out, time_us);
        if (to_camera) {
            size_t kept = 0;
            uint16_t sequence = 1;
            for (size_t at = 0; at < out.size;) {
                const Scan frame = scan_a8(out.data + at, out.size - at);
                check(frame.result == Scan::Result::COMPLETE, "whole private frames", __FILE__, __LINE__);
                if (frame.result != Scan::Result::COMPLETE) {
                    break;
                }
                if (out.data[at + 10] != APCAM_GMCU_STATUS && out.data[at + 10] != APCAM_GMCU_HEALTH) {
                    memmove(out.data + kept, out.data + at, frame.size);
                    put_u16(out.data + kept + 5, sequence++);
                    put_u16(out.data + kept + frame.size - 2, crc16_xmodem(out.data + kept, frame.size - 2U));
                    kept += frame.size;
                }
                at += frame.size;
            }
            out.size = kept;
        }
        return out;
    }

    void raw(bool to_camera, Bytes &out, uint32_t time_us = 200000)
    {
        out.size = 0;
        for (uint32_t done = 0; done < time_us; done += 1000) {
            now_us += 1000;
            uint8_t part[64];
            const size_t size = to_camera ? link.pull_camera(part, sizeof(part), now_us)
                                          : link.pull_external(part, sizeof(part), now_us);
            if (out.size + size <= sizeof(out.data)) {
                memcpy(out.data + out.size, part, size);
                out.size += size;
            }
        }
    }
};

}  // namespace Protocol_Test
