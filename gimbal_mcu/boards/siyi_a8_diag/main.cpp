// Permanently inhibited diagnostic around the real portable controller.
#include "../../core/controller.h"
#include "../renode_cortex_m/boot.h"
#include "board.h"
#include "profile.h"
#include "uart.h"

using namespace Diagnostic;

__attribute__((used)) const Renode::Identity image_identity = {"GMCU-ID", 1, "siyi_a8_diag", "pid_min_v1"};

static Gimbal::Controller controller;
static Uart link;

// Observation record read by the harness at the trace write.
struct Snapshot {
    uint32_t epoch, tick, now_us, age_us, valid_axes, state, faults, checks, enabled_axes, drive_kinds;
    float torque_nm[3];
    uint32_t lease_source, steps, missed, prefix, checksum, timeout, destination, overflow, rejected, opcode;
    uint32_t clears, startup;
    const void *controller;
    uint32_t controller_bytes;
};
static_assert(sizeof(Snapshot) == 108);

[[noreturn]] void Renode::image_main(uint32_t epoch, bool startup)
{
    const auto sensor = reinterpret_cast<volatile const uint32_t *>(SENSOR);
    link.init();
    startup = controller.init(profile, gains) == Gimbal::Config_Error::NONE && startup;
    uint32_t checks = 0;
    uint32_t clears = 0;
    for (;;) {
        const Tick tick = next_tick();
        if (link.poll(tick.now_us)) {
            clears += controller.clear_fault();
        }
        const uint32_t age_us = sensor[0];
        Gimbal::Sample sample{};
        sample.time_us = tick.now_us - age_us;  // an age before reset wraps into the future
        sample.valid_axes = static_cast<uint8_t>(sensor[1]);
        sample.calibrated_axes = Gimbal::ALL_AXES;  // synthetic joints
        const bool checking = controller.state() == Gimbal::State::CHECKS;
        Gimbal::Output requested;
        controller.step(tick.now_us, sample, nullptr, requested);
        checks += checking && controller.state() == Gimbal::State::READY;
        // No actuator path exists. Report the raw request so the harness also detects
        // a controller that asks for motion behind the hard inhibit.
        Inhibited_Drive::apply(requested);
        const Gimbal::Counters &counters = controller.counters();
        const Snapshot snapshot{
            epoch, tick.number, static_cast<uint32_t>(tick.now_us), age_us, sample.valid_axes,
            static_cast<uint32_t>(requested.state), requested.fault_bits, checks, requested.enabled_axes,
            static_cast<uint32_t>(requested.axis[0].kind) | static_cast<uint32_t>(requested.axis[1].kind) << 8 |
                static_cast<uint32_t>(requested.axis[2].kind) << 16,
            {requested.axis[0].torque_nm, requested.axis[1].torque_nm, requested.axis[2].torque_nm},
            static_cast<uint32_t>(requested.lease_source), counters.ticks, counters.missed_deadlines, link.prefix,
            link.checksum, link.timeout, link.destination, link.overflow, link.rejected, link.opcode,
            clears, startup, &controller, sizeof(controller)};
        asm volatile("" ::: "memory");
        *reinterpret_cast<const Snapshot *volatile *>(Board::trace) = &snapshot;
        asm volatile("" ::: "memory");
    }
}
