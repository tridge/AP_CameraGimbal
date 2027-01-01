// What the gimbal reports and how fast it stops, against the plant's truth.
#include "rig.h"
int main() {
    for (bool inv : {false, true}) {
        { Rig r(inv); r.fly(4); r.fly(1, order(Mode::ANGLE, 7, 3, 0, 0, 0)); // move all axes: each reported rate is the slope of its reported angle
            double off[3]{}, most[3]{}, before[3]{}; int k = 0; float aim = 0;
            const Command c = order(Mode::ANGLE, 7, 3, 12 * D, -20 * D, 50 * D);
            r.fly(2, c, [&] { if (++k % 40) return; const auto s = r.pointing.status(); for (int i = 0; i < 3; i++) { if (k > 40) { const double slope = (s.angle_rad[i] - before[i]) / .01; most[i] = std::fmax(most[i], fabs(slope)); off[i] = std::fmax(off[i], fabs(s.rate_rads[i] - slope)); } before[i] = s.angle_rad[i]; } aim = std::fmax(aim, fabs(r.out.setpoint_rad[YAW] - r.plant.joint[YAW])); });
            const char *names[] = {"roll", "pitch", "yaw"}; for (int i = 0; i < 3; i++) { char n[80]; snprintf(n, 80, "%s rate reported during a move of %.0f deg/s, error deg/s", names[i], most[i] / D); check(n, most[i] > 5 * D && off[i] < .25 * most[i], off[i] / D); }
            check("reports an aim ahead of the joint while it moves, deg", aim > .5 * D && aim < 15 * D, aim / D); }
        for (int axis : {0, 1, 2}) { // the board reports a drive fault for one tick, at any phase of the controller
            for (int phase : {0, 1, 2, 3}) { Rig r(inv); r.fly(4); for (int i = 0; i < phase; i++) r.step(); const uint64_t at = r.us() - 100; r.tamper = [&](Rig &q) { q.in.drive_fault_axes = 1 << axis; q.in.drive_fault_time_us = at; }; r.step(); r.tamper = nullptr; r.in.drive_fault_axes = 0;
                bool off = r.out.enabled_axes == 0; for (int i = 0; i < 3; i++) off = off && r.out.axis[i].voltage_v == 0; r.run(.01);
                if (phase == 0 || !off) check("a drive fault stops every drive on its own tick", off, phase);
                if (phase == 0 || r.out.drive_fault_time_us != at) check("and keeps the board's time, us", r.out.drive_fault_time_us == at && r.out.state == State::FAULT, double(int64_t(r.out.drive_fault_time_us - at))); }
            Rig r(inv); r.fly(4); r.tamper = [&](Rig &q) { q.in.calibrated_axes = ALL_AXES & ~(1 << axis); }; r.step(); check("an uncalibrated axis stops every drive on its own tick", r.out.enabled_axes == 0 && r.out.axis[axis].voltage_v == 0, r.out.enabled_axes); }
        { Rig r(inv); r.fly(4); r.send(order(Mode::RATE, 6, 2, 0, -10 * D, 30 * D)); r.run(.5); const bool moving = fabs(r.plant.rate[YAW]) > 10 * D; r.send(order(Mode::HOLD, 0, 0, 0, 0, 0)); r.run(.6); const double y = r.plant.joint[YAW], p = r.plant.joint[PITCH]; r.fly(3);
            check("a stop during a rate ends it, drift deg", moving && std::hypot(r.plant.joint[YAW] - y, r.plant.joint[PITCH] - p) < .3 * D, std::hypot(r.plant.joint[YAW] - y, r.plant.joint[PITCH] - p) / D); }
        { Rig r(inv); r.fly(4); r.send(order(Mode::ANGLE, 6, 2, 0, -60 * D, 60 * D)); r.run(.3); r.send(order(Mode::RATE, 4, 0, 0, 0, 5 * D)); r.run(.3); const double p = r.plant.elevation(); for (int i = 0; i < 20; i++) { r.send(order(Mode::RATE, 4, 0, 0, 0, 5 * D)); r.run(.1); }
            check("a yaw rate takes over from an angle, pitch goes on by deg", fabs(r.plant.elevation() - p) < 3 * D, fabs(r.plant.elevation() - p) / D); }
        { Rig r(inv); r.fly(4); r.tamper = [](Rig &q) { q.in.imu_valid = false; }; r.run(.5); const bool fault = r.out.state == State::FAULT; r.tamper = nullptr; r.run(.5); const bool cleared = r.pointing.clear_fault(); r.run(.1); const auto bits = r.pointing.status().sensor_faults; const bool armed = r.pointing.arm(Source::VEHICLE); r.fly(4);
            check("a sensor fault clears completely and the gimbal flies again", fault && cleared && !bits && armed && r.out.state == State::ACTIVE && r.state() == Stabiliser_State::STABILISE && fabs(r.plant.elevation()) < .5 * D, r.out.fault_bits); }
    }
    return failures != 0;
}
