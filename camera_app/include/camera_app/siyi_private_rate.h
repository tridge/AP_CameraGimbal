#pragma once

#include <stdint.h>

struct ca_backend;

// A private demand can mask even a successful public stop. Keep the deadline
// on the backend so a failed release survives an ROI or control mode change.
struct ca_siyi_private_rate {
    uint64_t deadline_ms;
    bool stopping;
    bool forwarded_demand;

    static int write(ca_backend *backend, const uint8_t payload[2]);

    // The MCU may still be driving at a rate set by a previous process.
    void startup(ca_backend *backend)
    {
        deadline_ms = 1;
        release(backend);
    }

    int release(ca_backend *backend)
    {
        if (!deadline_ms) return 0;
        stopping = true;
        const uint8_t zero[2] = {};
        // Repeat the release in case a frame was lost. Do not schedule a
        // delayed duplicate that could cancel the next controller's command.
        const int first = write(backend, zero);
        const int second = write(backend, zero);
        if (first < 0 && second < 0) {
            // Retry on the next periodic tick, not at the old demand deadline.
            deadline_ms = 1;
            return -1;
        }
        deadline_ms = 0;
        stopping = false;
        forwarded_demand = false;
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
        forwarded_demand = false;
        if (write(backend, payload) == 0) return 0;
        release(backend);
        return -1;
    }

    // The MCU ignores rates beyond +/-100. Forwarding one would extend the
    // deadline of the demand it is still following.
    static bool valid_forward(uint8_t command, const uint8_t *payload, uint16_t length)
    {
        if (command != 0x9a) return true;
        if (length != 2) return false;
        for (unsigned i = 0; i < 2; i++) {
            const int8_t rate = int8_t(payload[i]);
            if (rate < -100 || rate > 100) return false;
        }
        return true;
    }

    static bool valid_preset(uint8_t command, const uint8_t *payload, uint16_t length)
    {
#ifdef CAMERA_APP_ZT30_DEV
        (void)command; (void)payload; (void)length;
        return false; // Native ZT30 rejects presets.
#else
        return command == 0x9b && length == 1 && payload[0] >= 1 && payload[0] <= 4;
#endif
    }

    // A forwarded controller's demand is stopped if that controller goes quiet.
    void forwarded(uint8_t command, const uint8_t *payload, uint16_t length, uint64_t now)
    {
        if (command != 0x9a || length != 2) return;
        stopping = false;
        forwarded_demand = true;
        // Also after a zero demand, so a lost stop frame is repeated.
        deadline_ms = now + ((payload[0] || payload[1]) ? 1000 : 150);
    }

    // A refresh from the forwarding controller replaces its own demand.
    // A frame the MCU ignores must not stop a valid demand.
    bool forward_needs_release(uint8_t command, const uint8_t *payload, uint16_t length) const
    {
        if (command == 0x9a)
            return !forwarded_demand && valid_forward(command, payload, length);
        return valid_preset(command, payload, length);
    }

    void periodic(ca_backend *backend, uint64_t now)
    {
        if (deadline_ms && now >= deadline_ms && release(backend) < 0)
            deadline_ms = now + 50;
    }
};
