// The adapter against the real controller core.
#include "../core/controller.h"
#include "../protocols/adapter.h"
#include "../boards/sim_a8/profile.h"
#include "protocol_check.h"
#include "protocol_vectors.h"

namespace Protocol_Test {
unsigned failures;
unsigned checks;
}  // namespace Protocol_Test
using namespace Protocol_Test;

int main()
{
    Gimbal::Controller controller{};
    CHECK(controller.init(Gimbal::sim_a8_profile, Gimbal::sim_a8_gains) == Gimbal::Config_Error::NONE);
    Gimbal::Sample sample{};
    sample.valid_axes = Gimbal::ALL_AXES;
    Gimbal::Output output{};
    Config config;
    config.system_id = 1;
    Link link(config);
    uint64_t now_us = 1000000;
    const auto tick = [&]() {
        now_us += 1000;
        sample.time_us = now_us;
        Motion_Command request;
        Gimbal::Command command{};
        const bool any = link.take_command(now_us, request);
        if (any) {
            command = controller_command(request);
        }
        controller.step(now_us, sample, any ? &command : nullptr, output);
        link.update(now_us, link_status(sample, output, Mounting::UPRIGHT));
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

    // The camera owns the lease, so the vehicle is refused. Earth-frame targets too.
    for (uint8_t byte : Vectors::sa_vehicle) link.receive_external(byte, now_us);
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::LEASE_HELD);
    controller.disarm();
    tick();
    tick();
    CHECK(controller.arm(Gimbal::Source::VEHICLE));
    tick();
    for (uint8_t byte : Vectors::sa_lock) link.receive_external(byte, now_us);
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::BAD_FRAME);
    for (uint8_t byte : Vectors::sa_vehicle) link.receive_external(byte, now_us);
    tick();
    CHECK(output.command_result == Gimbal::Command_Result::ACCEPTED);

    output.state = Gimbal::State::FAULT;
    output.fault_bits = Gimbal::fault_bit(Gimbal::Fault::DRIVE);
    const Status status = link_status(sample, output, Mounting::INVERTED);
    CHECK(status.faulted && status.mavlink_failure_flags == 32 && status.pose_valid);
    printf("%s adapter: %u checks, %u failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
