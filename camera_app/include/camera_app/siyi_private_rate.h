#pragma once

#include <stdint.h>

struct ca_backend;

// A private demand can mask even a successful public stop. Keep the deadline
// on the backend so a failed release survives an ROI or control mode change.
struct ca_siyi_private_rate {
    uint64_t deadline_ms;
    bool stopping;

    static int write(ca_backend *backend, const uint8_t payload[2]);

    int release(ca_backend *backend)
    {
        if (!deadline_ms) return 0;
        stopping = true;
        const uint8_t zero[2] = {};
        // Repeat the release in case a frame was lost. Do not schedule a
        // delayed duplicate that could cancel the next controller's command.
        const int first = write(backend, zero);
        const int second = write(backend, zero);
        if (first < 0 && second < 0) return -1;
        deadline_ms = 0;
        stopping = false;
        return 0;
    }

    int command(ca_backend *backend, const uint8_t payload[2], uint64_t now)
    {
        if (!payload[0] && !payload[1]) {
            // A centred ROI can be the first demand after another controller.
            return deadline_ms ? release(backend) : write(backend, payload);
        }
        if (stopping && release(backend) < 0) return -1;
        // ROI updates at 20 Hz. Arm before writing in case a partial write
        // reaches the MCU even when the transport reports an error.
        deadline_ms = now + 150;
        if (write(backend, payload) == 0) return 0;
        release(backend);
        return -1;
    }

    void periodic(ca_backend *backend, uint64_t now)
    {
        if (deadline_ms && now >= deadline_ms && release(backend) < 0)
            deadline_ms = now + 50;
    }
};
