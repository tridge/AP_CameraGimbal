// The adapter against the real controller core.
#include "../core/controller.h"
#include "../protocols/adapter.h"
#include "../boards/sim_a8/profile.h"
#include "model_motor.h"
#include "protocol_check.h"
#include "protocol_vectors.h"
#include <initializer_list>

namespace Protocol_Test {
unsigned failures;
unsigned checks;
}  // namespace Protocol_Test
using namespace Protocol_Test;

// Joined to a camera that may be too old, the link passes no motion on before the camera has
// answered 6B/64 with this start's boot_id.
static void old_camera()
{
    Config config;
    config.system_id = 1;
    config.boot_id = 0x01020304;
    config.camera_must_answer = true;
    Link link(config);
    uint64_t now_us = 1000000;
    const auto asks = [&]() {
        now_us += 1000000;
        link.update(now_us, Status{});
        for (uint8_t byte : Vectors::rate_1_2_private) link.receive_camera(byte, now_us);
        for (uint8_t byte : Vectors::sa_vehicle) link.receive_external(byte, now_us);
        Motion_Command request;
        bool any = false;
        while (link.take_command(now_us, request)) any = true;
        return any;
    };
    const auto answer = [&](uint8_t flags, uint32_t boot_id, size_t size) {
        uint8_t payload[APCAM_GMCU_HEALTH_ANSWER_SIZE], frame[32];
        apcam_gmcu_put_u32(payload, boot_id);
        const size_t total = build_a8(frame, sizeof(frame), flags, 7, APCAM_GMCU_HEALTH, payload, size);
        frame[7] = 0x2C;  // from the camera
        frame[8] = 0x2E;
        put_u16(frame + total - 2, crc16_xmodem(frame, total - 2));
        for (size_t i = 0; i < total; i++) link.receive_camera(frame[i], now_us);
    };
    CHECK(!asks());
    answer(9, config.boot_id ^ 1, 4);
    answer(8, config.boot_id, 4);
    answer(9, config.boot_id, 3);
    CHECK(!asks() && link.counters().refused > 0);
    answer(9, config.boot_id, 4);
    CHECK(asks());
}

int main()
{
    old_camera();
    Gimbal::Controller controller{};
    CHECK(controller.init(Gimbal::sim_a8_profile, Gimbal::sim_a8_gains) == Gimbal::Config_Error::NONE);
    Gimbal::Sample sample{};
    sample.valid_axes = sample.calibrated_axes = Gimbal::ALL_AXES;
    Gimbal::Output output{};
    Config config;
    config.system_id = 1;
    Link link(config);
    Reporter reporter;
    uint64_t now_us = 1000000;
    const auto tick = [&]() {
        now_us += 1000;
        sample.time_us = now_us;
        move_joints(Motor::WORKING, output, sample);
        Motion_Command request;
        Gimbal::Command command{};
        const bool any = link.take_command(now_us, request);
        if (any) {
            command = controller_command(request);
        }
        controller.step(now_us, sample, any ? &command : nullptr, output);
        link.update(now_us, reporter.report(now_us, sample, any ? &command : nullptr, output, Mounting::UPRIGHT));
    };
    const auto camera = [&](const uint8_t *data, size_t size) {
        for (size_t i = 0; i < size; i++) link.receive_camera(data[i], now_us);
    };
    tick();
    // Received before arming: refused now, and not remembered afterwards.
    camera(Vectors::angle_1_1_private, sizeof(Vectors::angle_1_1_private));
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::NOT_ACTIVE);
    CHECK(controller.arm(Gimbal::Source::CAMERA));
    tick();
    CHECK(output.state == Gimbal::State::ACTIVE && output.setpoint_rad[Gimbal::YAW] == 0.0f);

    camera(Vectors::rate_1_2_private, sizeof(Vectors::rate_1_2_private));
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::ACCEPTED);
    for (uint8_t i = 0; i < 100; i++) tick();
    CHECK(output.setpoint_rads[Gimbal::YAW] > 0.05f);
    for (int i = 0; i < 1000; i++) tick();
    CHECK(output.setpoint_rads[Gimbal::YAW] == 0.0f);  // both native stops lost
    CHECK(output.state == Gimbal::State::ACTIVE && output.fault_bits == 0);

    // The vehicle takes control from the camera at once. Earth-frame targets are refused.
    for (uint8_t byte : Vectors::sa_vehicle) link.receive_external(byte, now_us);
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::ACCEPTED && output.lease_source == Gimbal::Source::VEHICLE);
    controller.disarm();
    tick();
    tick();
    CHECK(controller.arm(Gimbal::Source::VEHICLE));
    tick();
    for (uint8_t byte : Vectors::sa_lock) link.receive_external(byte, now_us);
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::BAD_FRAME);

    // The reason for a refusal stays in the status for a second, and ends with an accepted command.
    const auto refusal = [&](Gimbal::Command_Result result, uint64_t later_us) {
        Gimbal::Output said = output;
        said.command_result = result;
        return reporter.report(now_us + later_us, sample, nullptr, said, Mounting::UPRIGHT).refusal;
    };
    for (const Gimbal::Command_Result reason : {Gimbal::Command_Result::NO_ATTITUDE, Gimbal::Command_Result::NO_HEADING}) {
        CHECK(refusal(reason, 0) == (reason == Gimbal::Command_Result::NO_ATTITUDE ? 13 : 14));
        CHECK(refusal(Gimbal::Command_Result::NONE, 999999) != 0);
        CHECK(refusal(Gimbal::Command_Result::NONE, 1000000) == 0);
        CHECK(refusal(reason, 0) != 0 && refusal(Gimbal::Command_Result::ACCEPTED, 1000) == 0);
    }
    // An axis that gives way is reported, with its reason, without a fault.
    Gimbal::Output soft = output;
    soft.degraded_axes = 5;
    soft.degraded_reason[Gimbal::ROLL] = Gimbal::Degraded::HELD;
    soft.degraded_reason[Gimbal::YAW] = Gimbal::Degraded::TRACKING;
    const Status yielding = reporter.report(now_us, sample, nullptr, soft, Mounting::UPRIGHT);
    CHECK(yielding.health == 2 && yielding.degraded_axes == (1 | 32) && yielding.fault_bits == 0);
    for (uint8_t byte : Vectors::sa_vehicle) link.receive_external(byte, now_us);
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::ACCEPTED);

    CHECK(controller.state() == Gimbal::State::ACTIVE);

    // Every controller fault reaches the vehicle: a broad flag in the attitude status and
    // the exact code in the heartbeat, which continues without a usable pose.
    output.state = Gimbal::State::FAULT;
    for (uint8_t i = 0; i <= static_cast<uint8_t>(Gimbal::Fault::LAST); i++) {
        const Gimbal::Fault fault = static_cast<Gimbal::Fault>(i);
        output.fault_bits = Gimbal::fault_bit(fault);
        const Status status = reporter.report(now_us, sample, nullptr, output, Mounting::UPRIGHT);
        CHECK(status.health == 3 && status.state == APCAM_GMCU_FAULT && status.mode == 255);
        uint32_t flag = 64;  // software
        switch (fault) {
        case Gimbal::Fault::DRIVE:
        case Gimbal::Fault::OVERSPEED:
        case Gimbal::Fault::OPPOSED:
        case Gimbal::Fault::STALLED:
        case Gimbal::Fault::TRACKING:
        case Gimbal::Fault::OVERLOAD: flag = 32; break;
        case Gimbal::Fault::SAMPLE_FUTURE:
        case Gimbal::Fault::SAMPLE_REVERSED:
        case Gimbal::Fault::SAMPLE_STALE:
        case Gimbal::Fault::AXIS_INVALID:
        case Gimbal::Fault::NON_FINITE:
        case Gimbal::Fault::SENSOR_MISMATCH:
        case Gimbal::Fault::UNCALIBRATED: flag = 8; break;
        default: break;
        }
        uint8_t attitude[ATTITUDE_STATUS_SIZE];
        encode_attitude_status(attitude, status, 1);
        uint8_t heartbeat[HEARTBEAT_SIZE];
        encode_heartbeat(heartbeat, status);
        CHECK(get_u32(attitude + 32) == flag);
        CHECK(get_u32(heartbeat) == output.fault_bits && heartbeat[7] == 5);
    }
    {
        Gimbal::Sample moving{};
        moving.valid_axes = Gimbal::ALL_AXES;
        for (uint8_t i = 0; i < 3; i++) {
            moving.angle_rad[i] = 0.1f * static_cast<float>(i + 1);
            moving.rate_rads[i] = -0.3f * static_cast<float>(i + 1);
        }
        Gimbal::Output idle{};
        idle.stop_reason = Gimbal::Stop_Reason::LEASE_EXPIRED;
        Reporter fresh;
        const Status status = fresh.report(1, moving, nullptr, idle, Mounting::UPRIGHT);
        for (uint8_t i = 0; i < 3; i++) {
            CHECK(status.angle_rad[i] == moving.angle_rad[i] && status.rate_rads[i] == moving.rate_rads[i]);
        }
        CHECK(status.stop_reason == 2);
    }
    printf("%s adapter: %u checks, %u failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
