// Built once per algorithm with its matching board profile. Requirements from
// docs/gimbal-mcu.md section 3.
#include "check.h"

#include "../core/units.h"

#if defined(GIMBAL_ALGORITHM_PID_MIN)
#include "../boards/sim_a8/profile.h"
#elif defined(GIMBAL_ALGORITHM_PID_VOLTAGE)
#include "../boards/sim_a8_voltage/profile.h"
#else
#include "../boards/sim_two_axis/profile.h"
#endif

using namespace Gimbal;
using namespace Test;

unsigned Test::failures = 0;
const char *Test::requirement = "";
const char *Test::test_case = "";

namespace {

#if defined(GIMBAL_ALGORITHM_PID_MIN)
constexpr Drive_Kind DRIVE = Drive_Kind::TORQUE;
const Profile &board = sim_a8_profile;
const Gain_Set &board_gains = sim_a8_gains;
#elif defined(GIMBAL_ALGORITHM_PID_VOLTAGE)
constexpr Drive_Kind DRIVE = Drive_Kind::VOLTAGE;
const Profile &board = sim_a8_voltage_profile;
const Gain_Set &board_gains = sim_a8_voltage_gains;
#else
constexpr Drive_Kind DRIVE = Drive_Kind::POSITION;
const Profile &board = sim_two_axis_profile;
const Gain_Set &board_gains = sim_two_axis_gains;
#endif
constexpr bool EFFORT_BUILD = DRIVE != Drive_Kind::POSITION;
constexpr uint8_t BOARD_AXES = EFFORT_BUILD ? ALL_AXES : axis_bit(PITCH) | axis_bit(YAW);

void test_descriptor()
{
    const Algorithm_Descriptor &algorithm = Controller::algorithm();
    yes("algorithm name", strcmp(algorithm.name, DRIVE == Drive_Kind::TORQUE ? "pid_min"
                                                  : EFFORT_BUILD ? "pid_voltage" : "servo_min") == 0);
    yes("drive type", algorithm.drive == DRIVE);
    equal<int>("inputs", algorithm.inputs, EFFORT_BUILD ? INPUT_ANGLE | INPUT_RATE : INPUT_ANGLE);
    // Five floats in struct axis_pid, two travel limits for the servo.
    equal("state bytes", algorithm.state_bytes, EFFORT_BUILD ? 20U : 8U);
    yes("labelled synthetic", board.synthetic);
}

void test_rejection()
{
    struct Record { Profile profile; Gain_Set gains; };
    struct { const char *name; Config_Error error; void (*apply)(Record &r); } const cases[] = {
        {"unmodified", Config_Error::NONE, [](Record &) {}},
        {"wrong drive", Config_Error::DRIVE_MISMATCH, [](Record &r) { r.profile.axis[YAW].drive = Drive_Kind::ANGULAR_RATE; }},
        {"opposite drive", Config_Error::DRIVE_MISMATCH, [](Record &r) {
             r.profile.axis[PITCH].drive = EFFORT_BUILD ? Drive_Kind::POSITION : Drive_Kind::TORQUE; }},
        {"missing input", Config_Error::INPUT_MISSING, [](Record &r) {
             r.profile.axis[YAW].inputs = EFFORT_BUILD ? INPUT_ANGLE : INPUT_RATE; }},
        {"absent axis keeps settings", Config_Error::ABSENT_AXIS, [](Record &r) { r.profile.axis[YAW].present = false; }},
        {"absent axis keeps gains", Config_Error::ABSENT_AXIS, [](Record &r) {
             r.profile.axis[ROLL] = Axis_Profile{}; r.gains.axis[ROLL] = {1.0f, 0.0f, 0.0f}; }},
        {"present axis undescribed", Config_Error::DRIVE_MISMATCH, [](Record &r) {
             r.profile.axis[ROLL] = Axis_Profile{}; r.gains.axis[ROLL] = Axis_Gains{};
             r.profile.axis[ROLL].present = true; }},
        {"no axes", Config_Error::NO_AXES, [](Record &r) {
             for (uint8_t i = 0; i < AXIS_COUNT; i++) { r.profile.axis[i] = Axis_Profile{}; r.gains.axis[i] = Axis_Gains{}; } }},
        {"other algorithm's gains", Config_Error::GAIN_IDENTITY, [](Record &r) {
             r.gains.algorithm = EFFORT_BUILD ? Algorithm_Id::SERVO_MIN : Algorithm_Id::PID_MIN; }},
        {"other version's gains", Config_Error::GAIN_IDENTITY, [](Record &r) { r.gains.algorithm_version++; }},
        {"other schema", Config_Error::GAIN_IDENTITY, [](Record &r) { r.gains.schema++; }},
        {"other numeric format", Config_Error::GAIN_IDENTITY, [](Record &r) { r.gains.format = Numeric_Format::NONE; }},
        {"other period", Config_Error::GAIN_IDENTITY, [](Record &r) { r.gains.period_us = 2000; }},
        {"negative gain", Config_Error::GAIN_VALUE, [](Record &r) { r.gains.axis[YAW].kp = -1.0f; }},
        {"NaN gain", Config_Error::GAIN_VALUE, [](Record &r) { r.gains.axis[PITCH].kd = NAN; }},
        {"reversed travel", Config_Error::TRAVEL, [](Record &r) { r.profile.axis[YAW].min_rad = 3.0f; }},
        {"centre outside travel", Config_Error::TRAVEL, [](Record &r) { r.profile.axis[YAW].centre_rad = 3.0f; }},
        {"continuous with limits", Config_Error::TRAVEL, [](Record &r) { r.profile.axis[YAW].continuous = true; }},
        {"no speed limit", Config_Error::AXIS_LIMITS, [](Record &r) { r.profile.axis[YAW].rate_max_rads = 0.0f; }},
        {"infinite acceleration", Config_Error::AXIS_LIMITS, [](Record &r) { r.profile.axis[YAW].accel_max_radss = INFINITY; }},
        {"torque limit contradicts drive", Config_Error::AXIS_LIMITS, [](Record &r) {
             r.profile.axis[YAW].torque_max_nm = DRIVE == Drive_Kind::TORQUE ? 0.0f : 0.1f; }},
        {"voltage limit contradicts drive", Config_Error::AXIS_LIMITS, [](Record &r) {
             r.profile.axis[YAW].voltage_max_v = DRIVE == Drive_Kind::VOLTAGE ? 0.0f : 5.0f; }},
        {"torque and voltage exchanged", DRIVE == Drive_Kind::POSITION ? Config_Error::NONE : Config_Error::DRIVE_MISMATCH,
         [](Record &r) {
             if (EFFORT_BUILD) {
                 Axis_Profile &axis = r.profile.axis[YAW];
                 axis.drive = DRIVE == Drive_Kind::TORQUE ? Drive_Kind::VOLTAGE : Drive_Kind::TORQUE;
                 const float torque_nm = axis.torque_max_nm;
                 axis.torque_max_nm = axis.voltage_max_v;
                 axis.voltage_max_v = torque_nm;
             } }},
        {"gains from the other effort drive", Config_Error::GAIN_IDENTITY, [](Record &r) {
             r.gains.algorithm = DRIVE == Drive_Kind::TORQUE ? Algorithm_Id::PID_VOLTAGE : Algorithm_Id::PID_MIN; }},
        {"no protection", EFFORT_BUILD ? Config_Error::PROTECTION : Config_Error::NONE,
         [](Record &r) { r.profile.axis[YAW].protection = Axis_Protection{}; }},
        {"no opposed-motion travel", EFFORT_BUILD ? Config_Error::PROTECTION : Config_Error::NONE,
         [](Record &r) { r.profile.axis[PITCH].protection.opposed_travel_rad = 0.0f; }},
        {"no stall time", Config_Error::PROTECTION, [](Record &r) { r.profile.axis[PITCH].protection.stall_us = 0; }},
        {"no tracking limit", Config_Error::PROTECTION, [](Record &r) { r.profile.axis[PITCH].protection.tracking_error_rad = 0.0f; }},
        {"no mismatch limit", EFFORT_BUILD ? Config_Error::PROTECTION : Config_Error::NONE,
         [](Record &r) { r.profile.axis[PITCH].protection.mismatch_rad = 0.0f; }},
        {"no degraded demand", EFFORT_BUILD ? Config_Error::PROTECTION : Config_Error::NONE,
         [](Record &r) { r.profile.axis[PITCH].protection.degraded_demand = 0.0f; }},
        {"no probe time", EFFORT_BUILD ? Config_Error::PROTECTION : Config_Error::NONE,
         [](Record &r) { r.profile.axis[PITCH].protection.probe_us = 0; }},
        {"no sustained limit", EFFORT_BUILD ? Config_Error::PROTECTION : Config_Error::NONE,
         [](Record &r) { r.profile.axis[PITCH].protection.sustained_us = 0; }},
        {"no held limit", Config_Error::PROTECTION, [](Record &r) { r.profile.axis[PITCH].protection.held_max_us = 0; }},
        {"yield inside the stall error", Config_Error::PROTECTION, [](Record &r) { r.profile.axis[PITCH].protection.yield_error_rad = 0.001f; }},
        {"infinite stall error", Config_Error::PROTECTION, [](Record &r) { r.profile.axis[YAW].protection.stall_error_rad = INFINITY; }},
        {"opposed demand above full", Config_Error::PROTECTION, [](Record &r) { r.profile.axis[YAW].protection.opposed_demand = 1.01f; }},
        {"start-up half set", Config_Error::PROTECTION, [](Record &r) {
             r.profile.axis[YAW].protection.startup_demand = 0.3f; r.profile.axis[YAW].protection.startup_travel_rad = 0.0f; }},
        {"start-up check off", Config_Error::NONE, [](Record &r) {
             Axis_Protection &p = r.profile.axis[YAW].protection;
             p.startup_demand = 0.0f; p.startup_travel_rad = 0.0f; p.startup_hold_rad = 0.0f; p.startup_hold_us = 0; }},
        {"zero minimum period", Config_Error::TIMING, [](Record &r) { r.profile.period_min_us = 0; }},
        {"lease shorter than a command", Config_Error::TIMING, [](Record &r) { r.profile.lease_us = 1; }},
        {"period beyond the algorithm", Config_Error::ALGORITHM_PERIOD, [](Record &r) { r.profile.period_max_us = 20001; }},
        {"period below the algorithm", Config_Error::ALGORITHM_PERIOD, [](Record &r) { r.profile.period_min_us = 499; }},
    };
    for (const auto &item : cases) {
        Record record{board, board_gains};
        item.apply(record);
        Controller controller;
        equal(item.name, controller.init(record.profile, record.gains), item.error);
        printf("{\"configuration\":\"%s\",\"reason\":\"%s\"}\n", item.name, config_error_name(item.error));
        Sample sample{};
        sample.valid_axes = sample.calibrated_axes = ALL_AXES;
        Output output;
        for (uint64_t now_us = 1000; now_us <= 3000; now_us += 1000) {
            sample.time_us = now_us;
            controller.step(now_us, sample, nullptr, output);
        }
        equal("arms only when accepted", controller.arm(Source::CAMERA), item.error == Config_Error::NONE);
    }
}

void test_outputs()
{
    Rig rig(board, board_gains);
    if (!EFFORT_BUILD) {
        // Data for an axis or input that does not exist must not matter.
        rig.sample.angle_rad[ROLL] = NAN;
        rig.sample.rate_rads[PITCH] = INFINITY;
        rig.sample.drive_fault_axes = axis_bit(ROLL);
    }
    rig.sample.angle_rad[YAW] = 0.1f;
    rig.activate();
    equal<int>("enabled axes", rig.output.enabled_axes, BOARD_AXES);
    Command command = rig.command(Mode::ANGLE, 5000000, axis_bit(ROLL));
    rig.tick(&command);
    equal("roll command", rig.output.command_result,
          EFFORT_BUILD ? Command_Result::ACCEPTED : Command_Result::BAD_AXES);
    command = rig.command(Mode::ANGLE, 5000000, axis_bit(PITCH) | axis_bit(YAW));
    command.angle_rad[PITCH] = radians_from_deg(-200.0f);
    command.angle_rad[YAW] = radians_from_deg(20.0f);
    // A first-order servo with a 20 ms lag, or a damped inertia driven by the demand.
    const float tolerance_deg = EFFORT_BUILD ? 0.25f : 0.01f;
    bool units_valid = true;
    for (int i = 0; i < 3000; i++) {
        rig.tick(i ? nullptr : &command);
        for (const uint8_t axis : {PITCH, YAW}) {
            const Axis_Output &demand = rig.output.axis[axis];
            units_valid = units_valid && demand.rate_rads == 0.0f &&
                          demand.kind == DRIVE &&
                          (DRIVE == Drive_Kind::TORQUE ? fabsf(demand.torque_nm) <= 0.020f : demand.torque_nm == 0.0f) &&
                          (DRIVE == Drive_Kind::VOLTAGE ? fabsf(demand.voltage_v) <= 5.0f : demand.voltage_v == 0.0f) &&
                          (DRIVE == Drive_Kind::POSITION || demand.position_rad == 0.0f);
            float &angle = rig.sample.angle_rad[axis];
            float &rate = rig.sample.rate_rads[axis];
            if (EFFORT_BUILD) {
                const float torque_nm = demand.torque_nm + 0.004f * demand.voltage_v;
                rate += (torque_nm - 0.0004f * rate) / 0.0002f * 0.001f;
                angle += rate * 0.001f;
            } else {
                angle += 0.05f * (demand.position_rad - angle);
            }
        }
    }
    yes("only the declared demand is set", units_valid);
    near("yaw reaches its target", deg_from_radians(rig.sample.angle_rad[YAW]), 20.0, static_cast<double>(tolerance_deg));
    near("pitch stops at its travel limit", deg_from_radians(rig.sample.angle_rad[PITCH]),
         EFFORT_BUILD ? -90.0 : -80.0, static_cast<double>(tolerance_deg));
    if (!EFFORT_BUILD) {
        near("position is the demand", rig.output.axis[YAW].position_rad, 20.0 * 3.14159265 / 180, 1e-6);
        rig.sample.angle_rad[YAW] = 0.0f;
        rig.controller.disarm();
        rig.tick();
        rig.controller.arm(Source::CAMERA);
        rig.tick();
        yes("zero position is an enabled setpoint",
            rig.output.axis[YAW].kind == Drive_Kind::POSITION && rig.output.axis[YAW].position_rad == 0.0f &&
                rig.output.enabled_axes == BOARD_AXES);
    }
}

// Every build must make the same decisions for this trace. The runner compares them.
void test_decision_trace()
{
    Rig rig(board, board_gains);
    unsigned enabled_ticks = 0;
    for (int i = 0; i < 400; i++) {
        Command command = rig.command(i % 60 < 30 ? Mode::RATE : Mode::RECENTER, 15000,
                                      axis_bit(PITCH) | axis_bit(YAW));
        command.rate_rads[YAW] = 0.4f;
        if (i == 70) {
            command.source = Source::WEB;
        }
        if (i == 90) {
            command.rate_rads[PITCH] = NAN;
        }
        const Sample good = rig.sample;
        uint32_t period_us = 1000;
        if (i == 5 || i == 130 || i == 230 || i == 330) {
            rig.controller.clear_fault();
            rig.controller.arm(Source::CAMERA);
        }
        if (i == 120 || i == 220) {
            rig.controller.clear_fault();
        }
        if (i == 100) {
            rig.sample.angle_rad[YAW] = NAN;
        } else if (i == 200) {
            period_us = 1501;
        } else if (i == 300) {
            rig.controller.disarm();
        } else if (i == 350) {
            rig.sample.drive_fault_axes = axis_bit(PITCH);
        }
        rig.tick(i % 10 == 0 ? &command : nullptr, period_us);
        rig.sample.angle_rad[YAW] = good.angle_rad[YAW];
        rig.sample.drive_fault_axes = 0;
        enabled_ticks += rig.output.enabled_axes == BOARD_AXES;
        printf("{\"decision\":[%d,%d,%d,%u,%d,%d,%d]}\n", i, static_cast<int>(rig.output.state),
               rig.output.enabled_axes == BOARD_AXES, static_cast<unsigned>(rig.output.fault_bits),
               static_cast<int>(rig.output.primary_fault), static_cast<int>(rig.output.command_result),
               static_cast<int>(rig.output.stop_reason));
    }
    // Armed at ticks 5-99, 130-199, 230-299 and 330-349.
    equal("enabled ticks", enabled_ticks, 95U + 70U + 70U + 20U);
}

const Case CASES[] = {
    {"PROFILE-DESCRIPTOR", "descriptor", test_descriptor},
    {"PROFILE-REJECT", "rejection", test_rejection},
    {"PROFILE-OUTPUT", "outputs", test_outputs},
    {"PROFILE-DECISIONS", "decision_trace", test_decision_trace},
};

}  // namespace

int main()
{
    return run(CASES);
}
