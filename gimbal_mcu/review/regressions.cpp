// Behaviour that the review found untested, on the reviewer's plant. usage: regressions [CASE]
#include "rig.h"

namespace {

constexpr uint32_t OVERSPEED = 1U << static_cast<unsigned>(Fault::OVERSPEED);
const char *wanted = nullptr;

bool want(const char *name) { return !wanted || !strcmp(wanted, name); }

Command keep_alive() { return order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0); }

double fastest(const Rig &r) { return std::fmax(fabs(r.plant.rate[0]), std::fmax(fabs(r.plant.rate[1]), fabs(r.plant.rate[2]))); }

}  // namespace

int main(int n, char **v)
{
    wanted = n > 1 ? v[1] : nullptr;
    if (want("violent-knock")) {  // stronger than the motor: it must let go, not chase
        Rig r; r.fly(4); r.fly(3, order(Mode::ANGLE, 4, 0, 0, 0, -120 * D)); r.fly(.5, order(Mode::HOLD, 7, 4, 0, 0, 0));
        r.plant.outside[2] = 650; r.run(.06); r.plant.outside[2] = 0; r.run(.02);
        check("the controller stops the motors", r.out.enabled_axes == 0 && r.out.fault_bits & OVERSPEED, r.out.fault_bits);
    }
    if (want("knock-heading")) {  // a slower push that LEVEL has to catch, then back to the old heading
        for (double at : {-120., -50., 60.}) {
            Rig r; r.fly(4); r.fly(3, order(Mode::ANGLE, 4, 0, 0, 0, at * D)); r.fly(.5, order(Mode::HOLD, 7, 4, 0, 0, 0)); const double h = r.plant.heading(); bool left = false; double most = 0;
            r.plant.outside[2] = 420; r.run(.035, [&] { left |= r.state() != Stabiliser_State::STABILISE; most = std::fmax(most, fabs(wrap(r.plant.heading() - h))); }); r.plant.outside[2] = 0;
            r.fly(8, keep_alive(), [&] { left |= r.state() != Stabiliser_State::STABILISE; most = std::fmax(most, fabs(wrap(r.plant.heading() - h))); });
            check("the push is hard enough to leave STABILISE, deg", left && !r.out.fault_bits, most / D);
            check("and the camera comes back to its heading, error deg", fabs(wrap(r.plant.heading() - h)) < 1 * D, wrap(r.plant.heading() - h) / D);
        }
    }
    if (want("railed-gyro")) for (int word : {0, 1, 2}) for (int ms : {1, 5}) {
        Rig r; r.fly(4); double w = 0;
        r.tamper = [&](Rig &q) { q.in.imu.gyro[word] = int16_t(32760 + (q.tick & 3)); }; r.run(ms / 1000.0, [&] { w = std::fmax(w, fastest(r)); });
        r.tamper = nullptr; r.fly(1, keep_alive(), [&] { w = std::fmax(w, fastest(r)); });
        check("a railed gyro word does not kick a joint, deg/s", w < 5 * D, w / D);
        check("and is no fault", !r.out.fault_bits && r.state() == Stabiliser_State::STABILISE, int(r.state()));
    }
    if (want("attitude-loss")) {  // the gyros stay on their rail for 20 ms
        Rig r; r.fly(4); r.fly(3, order(Mode::ANGLE, 2, 2, 0, -40 * D, 0));
        r.tamper = [&](Rig &q) { q.in.imu.gyro[1] = int16_t(32760 + (q.tick & 3)); }; r.run(.02);
        check("the camera centres", r.state() == Stabiliser_State::CENTRE, int(r.state()));
        check("and reports that it has no attitude", !r.pointing.status().aligned, r.pointing.status().aligned);
    }
    if (want("stuck-encoder")) for (int axis : {1, 2}) for (bool lock : {false, true}) {
        if (axis == 1 && lock) continue;
        Rig r; r.fly(4); const uint16_t count = r.in.encoder.count[axis]; const double from = r.plant.joint[axis]; double most = 0;
        r.tamper = [&](Rig &q) { q.in.encoder.count[axis] = count; };
        r.send(axis == 1 ? order(Mode::ANGLE, 2, 2, 0, -60 * D, 0, 4) : lock ? order(Mode::RATE, 4, 4, 0, 0, 8 * D, 4) : order(Mode::ANGLE, 4, 0, 0, 0, 60 * D, 4));
        r.run(3, [&] { most = std::fmax(most, fabs(r.plant.joint[axis] - from)); });
        check("an encoder stuck in a move is a fault", r.pointing.status().sensor_faults == 1U << unsigned(Sensor_Fault::ENCODER_STUCK), r.pointing.status().sensor_faults);
        check("before the joint has gone far, deg", most < 25 * D, most / D);
    }
    if (want("held-yaw-encoder")) for (bool inv : {false, true}) for (double to : {-90., -30., 30., 90.}) for (double turn : {0., 15.}) {
        // a hand holds yaw, its encoder fails, the hand lets go, and the vehicle turns or not
        Rig r(inv); r.vehicle = [&](double t) { return Own::Vehicle{{0, 0, turn * D * std::fmax(t - 7, 0)}, {}}; };
        r.fly(4); const double at = r.plant.joint[YAW]; r.tamper = [at](Rig &q) { q.plant.joint[YAW] = at; q.plant.rate[YAW] = 0; }; const Command c = order(Mode::ANGLE, 4, 0, 0, 0, to * D); r.fly(3, c);
        check("a held yaw joint is no fault", r.out.degraded_axes == 1 << YAW && !r.pointing.status().sensor_faults, r.out.degraded_axes);
        const uint16_t count = r.in.encoder.count[YAW]; const double from = r.plant.joint[YAW]; double most = 0, late = 0;
        r.tamper = [&](Rig &q) { q.in.encoder.count[YAW] = count; };
        r.fly(4, c, [&] { most = std::fmax(most, fabs(r.plant.joint[YAW] - from)); late = r.plant.heading(); });
        const double then = late; r.fly(1, c); char n[100]; snprintf(n, 100, "yaw let go with a dead encoder, target %g, vehicle %g deg/s: travel deg", to, turn);
        check(n, most < (turn ? 90 : 20) * D, most / D); check("and the camera rests, deg/s", fabs(wrap(r.plant.heading() - then)) < 2 * D, wrap(r.plant.heading() - then) / D);
    }
    if (want("held-encoder")) {
        const auto hold = [](Rig &r, double at) { r.tamper = [at](Rig &q) { q.plant.joint[PITCH] = at; q.plant.rate[PITCH] = 0; }; };
        {  // a hand holds the joint while the vehicle carries it round
            Rig r; r.fly(4); hold(r, r.plant.joint[PITCH]); r.fly(3, order(Mode::ANGLE, 2, 2, 0, -30 * D, 0));
            check("a held joint is reported", r.out.degraded_axes == 1 << PITCH, r.out.degraded_axes);
            const double since = r.t(); r.vehicle = [since](double t) { return Own::Vehicle{{0, 25 * D * std::fmin(t - since, 1), 0}, {}}; };
            r.fly(1.5, order(Mode::ANGLE, 2, 2, 0, -30 * D, 0)); check("and is no fault", !r.pointing.status().sensor_faults && !r.out.fault_bits, r.pointing.status().sensor_faults);
        }
        for (double target : {-30., -60., -85.}) {  // its encoder fails, then the hand lets go
            Rig r; r.fly(4); const double at = r.plant.joint[PITCH]; double most = 0; const Command c = order(Mode::ANGLE, 2, 2, 0, target * D, 0);
            hold(r, at); r.fly(2, c); const bool held = r.out.degraded_axes == 1 << PITCH;
            const uint16_t count = r.in.encoder.count[PITCH]; r.tamper = [&](Rig &q) { q.in.encoder.count[PITCH] = count; };
            r.fly(4, c, [&] { most = std::fmax(most, fabs(r.plant.joint[PITCH] - at)); });
            check("a dead encoder on a held joint is a fault", held && r.pointing.status().sensor_faults == 1U << unsigned(Sensor_Fault::ENCODER_STUCK), r.pointing.status().sensor_faults);
            check("before the joint has gone far, deg", most < 25 * D, most / D);
        }
    }
    if (want("turning-vehicle")) for (double rate : {20., 60., 120.}) {  // the joint rests while the camera turns along
        Rig r; r.vehicle = [&](double t) { return Own::Vehicle{{0, 0, wrap(rate * D * std::fmax(t - 5, 0))}, {}}; };
        r.fly(4); r.fly(20, order(Mode::ANGLE, 4, 0, 0, 0, 30 * D));
        check("follow through long turns is no fault", !r.out.fault_bits && !r.pointing.status().sensor_faults, r.pointing.status().sensor_faults);
    }
    if (want("expired-rate")) {
        for (int earth : {0, 4}) {
            Rig r; r.fly(4); r.send(order(Mode::RATE, 4, uint8_t(earth), 0, 0, 20 * D, .5)); r.run(.45); const double fast = fabs(r.plant.rate[2]);
            r.run(.5); const double at = r.plant.joint[2]; r.fly(2, keep_alive());
            check("a rate moves until it expires, deg/s", fast > 15 * D, fast / D);
            check("and then the joint rests, deg", fabs(r.plant.joint[2] - at) < .3 * D, (r.plant.joint[2] - at) / D);
        }
    }
    if (want("heading-report")) for (bool inverted : {false, true}) for (double heading : {-170., -60., 0., 100.}) {
        Rig r(inverted); r.aided = true; r.vehicle = [&](double) { return Own::Vehicle{{0, 0, heading * D}, {}}; };
        r.fly(5); r.fly(3, order(Mode::ANGLE, 6, 2, 0, -20 * D, 35 * D)); const auto &s = r.pointing.status();
        check("reported heading, error deg", s.heading_valid && fabs(wrap(s.heading_rad - r.plant.heading())) < 1 * D, wrap(s.heading_rad - r.plant.heading()) / D);
        check("reported yaw joint, error deg", fabs(wrap(s.angle_rad[YAW] - 35 * D)) < 1 * D, wrap(s.angle_rad[YAW] - 35 * D) / D);
        check("reported pitch, error deg", fabs(s.angle_rad[PITCH] - r.plant.elevation()) < 1 * D, (s.angle_rad[PITCH] - r.plant.elevation()) / D);
    }
    if (want("overload")) {
        const struct { double volts[3]; bool give_way; } cases[] = {{{0, 0, 4.3}, false}, {{0, 0, 4.75}, true}, {{0, 4.3, 0}, false}, {{0, 4.75, 0}, true},
            {{4.3, 0, 0}, false}, {{4.75, 0, 0}, true}, {{3.1, 3.1, 3.1}, false}, {{3.6, 3.6, 3.6}, true}};
        for (const auto &c : cases) {
            Rig r; r.fly(4); bool left = false; double since = 0;
            for (int i = 0; i < 2000; i++) { for (int a = 0; a < 3; a++) r.plant.outside[a] = c.volts[a] * r.plant.gain[a] * i / 2000; r.fly(.0005 * 0, keep_alive()); r.step(); }
            const double t = r.t(); r.run(.6, [&] { if (!left && r.state() != Stabiliser_State::STABILISE) { left = true; since = r.t() - t; } });
            char name[120]; snprintf(name, sizeof name, "steady %.2f %.2f %.2f V %s, after s", c.volts[0], c.volts[1], c.volts[2], c.give_way ? "gives way" : "is held");
            check(name, left == c.give_way && since < .3, since);
        }
    }
    if (want("stop-queue")) {
        const auto at_slot = [](Rig &r) { while (r.tick % 4 != 2) r.step(); };
        const auto stamp = [](Rig &r, Command c) { c.receipt_us = r.us() + 250; c.expiry_us += c.receipt_us; return c; };
        {
            Rig r; r.fly(4); at_slot(r); Command move = stamp(r, order(Mode::RATE, 4, 0, 0, 0, 20 * D, 3)); r.step(&move); Command stop = stamp(r, order(Mode::HOLD, 7, 0, 0, 0, 0)); r.step(&stop);
            const double at = r.plant.joint[2]; r.run(1); check("a stop replaces the order before it, deg", fabs(r.plant.joint[2] - at) < .3 * D, (r.plant.joint[2] - at) / D);
        }
        {
            Rig r; r.fly(4); r.send(order(Mode::RATE, 4, 0, 0, 0, 20 * D, 3)); r.run(.3); at_slot(r); Command stop = stamp(r, order(Mode::HOLD, 7, 0, 0, 0, 0)); r.step(&stop);
            Command other = stamp(r, order(Mode::HOLD, 7, 0, 0, 0, 0, 1, Source::CAMERA)); r.step(&other); r.run(.2);
            const double at = r.plant.joint[2]; r.run(.5); check("another sender's stop does not replace the owner's, deg", fabs(r.plant.joint[2] - at) < .3 * D, (r.plant.joint[2] - at) / D);
        }
    }
    return failures != 0;
}
