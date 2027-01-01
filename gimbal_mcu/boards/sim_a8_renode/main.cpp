// Simulation-only image. Torque leaves through the synthetic mailbox and nowhere else.
#include "../../core/controller.h"
#include "../renode_cortex_m/boot.h"
#include "../sim_a8/profile.h"
#include "mailbox.h"

using namespace Gimbal;

__attribute__((used)) const Renode::Identity image_identity = {
    "GMCU-ID", Mailbox::SCHEMA, "sim_a8_renode", "pid_min_v1"};

static Controller controller;

// Records are copied through word arrays, since a direct cast would break aliasing rules.
static bool receive(Mailbox::Request &request)
{
    const auto source = reinterpret_cast<volatile const uint32_t *>(Mailbox::REQUEST);
    uint32_t words[sizeof(request) / 4];
    constexpr size_t last = sizeof(words) / 4 - 1;
    const uint32_t before = source[last];
    for (size_t i = 0; i <= last; i++) {
        words[i] = source[i];
    }
    __builtin_memcpy(&request, words, sizeof(request));
    return before == words[last];
}

static void send(const Mailbox::Response &response)
{
    const auto target = reinterpret_cast<volatile uint32_t *>(Mailbox::RESPONSE);
    uint32_t words[sizeof(response) / 4];
    __builtin_memcpy(words, &response, sizeof(response));
    for (size_t i = 0; i < sizeof(words) / 4; i++) {
        target[i] = words[i];  // commit is the last word
    }
}

static float demand(const Axis_Output &axis)
{
    switch (axis.kind) {
    case Drive_Kind::TORQUE: return axis.torque_nm;
    case Drive_Kind::ANGULAR_RATE: return axis.rate_rads;
    case Drive_Kind::POSITION: return axis.position_rad;
    case Drive_Kind::VOLTAGE: return axis.voltage_v;
    case Drive_Kind::NONE: break;
    }
    return 0.0f;
}

[[noreturn]] void Renode::image_main(uint32_t epoch, bool startup)
{
    const bool usable = controller.init(sim_a8_profile, sim_a8_gains) == Config_Error::NONE && startup;
    for (;;) {
        const Tick tick = next_tick();
        static Mailbox::Request in;
        // An incoherent request gets no answer. The host sees a missing response.
        if (!usable || !receive(in) || in.commit != tick.number || in.tick != tick.number ||
            in.schema != Mailbox::SCHEMA || in.epoch != epoch || in.now_us != tick.now_us) {
            continue;
        }
        if (in.events & Mailbox::ARM) {
            controller.arm(Source::CAMERA);
        }
        if (in.events & Mailbox::DISARM) {
            controller.disarm();
        }
        if (in.events & Mailbox::CLEAR_FAULT) {
            controller.clear_fault();
        }
        Sample sample{};
        sample.time_us = in.sample_us;
        sample.valid_axes = static_cast<uint8_t>(in.valid_axes);
        sample.calibrated_axes = ALL_AXES;
        sample.drive_fault_axes = static_cast<uint8_t>(in.drive_fault_axes);
        Command command{};
        command.receipt_us = in.receipt_us;
        command.expiry_us = in.expiry_us;
        command.source = static_cast<Source>(in.source);
        command.mode = static_cast<Mode>(in.mode);
        command.earth_axes = static_cast<uint8_t>(in.frame);
        command.axes = static_cast<uint8_t>(in.axes);
        command.takeover = in.takeover != 0;
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            sample.angle_rad[i] = in.angle_rad[i];
            sample.rate_rads[i] = in.rate_rads[i];
            command.angle_rad[i] = in.target_rad[i];
            command.rate_rads[i] = in.target_rads[i];
        }
        Output output;
        controller.step(tick.now_us, sample, in.has_command ? &command : nullptr, output);

        Mailbox::Response out{};
        out.schema = Mailbox::SCHEMA;
        out.epoch = epoch;
        out.tick = tick.number;
        out.enabled_axes = output.enabled_axes;
        out.now_us = tick.now_us;
        out.fault_time_us = output.fault_time_us;
        out.fault_bits = output.fault_bits;
        out.primary_fault = static_cast<uint32_t>(output.primary_fault);
        out.state = static_cast<uint32_t>(output.state);
        out.stop_reason = static_cast<uint32_t>(output.stop_reason);
        out.command_result = static_cast<uint32_t>(output.command_result);
        out.lease_source = static_cast<uint32_t>(output.lease_source);
        out.saturated_axes = output.saturated_axes;
        out.unproven_axes = output.unproven_axes;
        out.drive_fault_time_us = output.drive_fault_time_us;
        out.degraded_axes = output.degraded_axes;
        out.uncalibrated_axes = output.uncalibrated_axes;
        out.probing = output.probing;
        for (uint8_t i = 0; i < AXIS_COUNT; i++) {
            out.degraded_reason[i] = static_cast<uint8_t>(output.degraded_reason[i]);
            out.kind[i] = static_cast<uint32_t>(output.axis[i].kind);
            out.demand[i] = demand(output.axis[i]);
            out.setpoint_rad[i] = output.setpoint_rad[i];
            out.setpoint_rads[i] = output.setpoint_rads[i];
        }
        out.commit = tick.number;
        send(out);
    }
}
