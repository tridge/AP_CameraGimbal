#pragma once

#include "board.h"
extern "C" {
#include "../../axis_pid.h"
}

namespace Diagnostic {

enum class State : uint32_t { BOOT, CHECKS, READY, ACTIVE, FAULT };

struct Sample {
    uint64_t time_us;
    uint32_t valid_axes;
    float angle_rad[3];
    float rate_rads[3];
};

// Temporary bring-up only. Replace this implementation with a wrapper around
// Gimbal::Controller here, including its init/disarm/clear and state inspection.
// Keep motion blocked at the UART boundary. No duplicate control law.
class Temporary_Controller_Stub {
public:
    void clear()
    {
        if (state == State::FAULT) {
            state = State::CHECKS;
            faults = 0;
            previous_us = 0;
            clears++;
        }
    }

    void step(uint64_t now_us, const Sample &sample, decltype(nullptr), Output &output)
    {
        output = {};
        steps++;
        if (sample.time_us > now_us || now_us - sample.time_us > Board::max_age_us) {
            faults |= 1;
        }
        if (previous_us && (now_us <= previous_us || now_us - previous_us > Board::max_interval_us)) {
            faults |= 2;
        }
        if (sample.valid_axes != Board::required_axes) {
            faults |= 4;
        }
        for (unsigned i = 0; i < 3; i++) {
            if (!__builtin_isfinite(sample.angle_rad[i]) || !__builtin_isfinite(sample.rate_rads[i])) {
                faults |= 4;
            }
        }
        if (faults) {
            state = State::FAULT;
        } else if (state == State::CHECKS || state == State::BOOT) {
            checks++;
            state = State::READY;
        }
        previous_us = now_us;
        output.faults = faults;
    }

    State state;
    uint32_t faults;
    uint32_t checks;
    uint32_t steps;
    uint32_t clears;
    uint32_t lease;
    float integral;
private:
    uint64_t previous_us;
};

using Controller = Temporary_Controller_Stub;
extern "C" __attribute__((used)) const char diagnostic_algorithm[] = "temporary_stub_v1";

} // namespace Diagnostic
