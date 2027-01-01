// Each case asserts the documented or safe behaviour. A FAIL is a reproduced defect.
#include "rig.h"
int main(int n, char **v) {
    auto want = [&](const char *c) { return n < 2 || !strcmp(v[1], c); };
    if (want("lease")) { // owner is gone after 4 s, another source sends refused takeovers
        Rig r; r.fly(4); Command c = order(Mode::ANGLE, 2, 0, 0, 0, 0, 1, Source::CAMERA); c.takeover = true; r.fly(12, c);
        check("a stranger's refused takeover must not renew the dead owner's lease", r.out.state != State::ACTIVE, int(r.out.lease_source));
    }
    if (want("lease-replay")) { // and it must not make the owner's queued command look replayed
        Rig r; r.fly(4); Command mine = order(Mode::HOLD, 7, 0, 0, 0, 0); mine.receipt_us = r.us() + 250; mine.expiry_us += mine.receipt_us;
        r.run(.002); Command c = order(Mode::ANGLE, 2, 0, 0, 0, 0, 1, Source::CAMERA); c.takeover = true; r.send(c);
        r.step(&mine); r.run(.001); check("a stranger's refused takeover must not block the owner's stop", r.last == Command_Result::ACCEPTED, int(r.last));
    }
    if (want("lost-stop")) { // STOP and a later command inside one controller period
        Rig r; r.fly(4); r.send(order(Mode::RATE, 2, 2, 0, -20 * D, 0, 4)); r.run(.5); const uint64_t now = r.us() + 250;
        while (r.tick % 4 != 2) r.step();
        Command stop = order(Mode::HOLD, 7, 0, 0, 0, 0); stop.receipt_us = r.us() + 250; stop.expiry_us += stop.receipt_us; r.step(&stop);
        Command junk = order(Mode::ANGLE, 2, 0, 0, 0, 0, 1, Source::CAMERA); junk.receipt_us = r.us() + 250; junk.expiry_us += junk.receipt_us; r.step(&junk);
        const double e = r.plant.elevation(); r.run(1.5); (void)now;
        check("a stop survives another source's command in the same millisecond", fabs(r.plant.elevation() - e) < 3 * D, (r.plant.elevation() - e) / D);
    }
    if (want("clear")) { // clear_fault() is refused while ACTIVE, so it must change nothing
        Rig r; r.fly(4, order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0)); r.fly(3, order(Mode::ANGLE, 2, 2, 0, -60 * D, 0)); const double e = r.plant.elevation(); double off = 0;
        const bool cleared = r.pointing.clear_fault(); r.run(1.5, [&] { off = std::fmax(off, fabs(r.plant.elevation() - e)); });
        check("refused clear_fault() leaves a flying gimbal alone", cleared || off < 2 * D, off / D);
    }
    if (want("nan")) { // only yaw is commanded, MAVLink style NaN means "ignore"
        Rig r; r.fly(4); r.send(order(Mode::ANGLE, 4, 0, NAN, NAN, 30 * D, 3)); r.run(2.5);
        check("accepted yaw target moves although ignored axes are NaN", r.last != Command_Result::ACCEPTED || fabs(r.plant.joint[2] - 30 * D) < 2 * D, r.plant.joint[2] / D);
    }
    if (want("range")) { Rig r; r.fly(4); r.send(order(Mode::ANGLE, 2, 2, 0, -150, 0, 3)); r.run(2.5); // rad
        check("accepted target beyond 100 rad is limited like one of 99", r.last != Command_Result::ACCEPTED || r.plant.elevation() < -80 * D, r.plant.elevation() / D); }
    if (want("hold")) { // "stop and hold the measured pose" with the target out of reach
        Rig r; double nose = 0; r.vehicle = [&](double) { return Own::Vehicle{{0, nose, 0}, {}}; }; r.fly(4);
        auto lift = [&](double to, double s) { const double from = nose; const long k = std::lround(s * 10); for (long i = 1; i <= k; i++) { const double a = nose, b = from + (to - from) * i / k; Command c = order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0); r.send(c); for (int j = 0; j < 395; j++) { nose = a + (b - a) * (j + 1) / 395; r.step(); } } };
        lift(30 * D, 3); r.fly(4, order(Mode::ANGLE, 2, 2, 0, -80 * D, 0)); const double stopped = r.plant.elevation(); // joint limit -90 from a nose at +30
        r.send(order(Mode::HOLD, 7, 2, 0, 0, 0)); r.fly(.5); lift(0, 3); r.fly(2);
        check("HOLD at a joint limit keeps the measured elevation", fabs(r.plant.elevation() - stopped) < 3 * D, (r.plant.elevation() - stopped) / D);
    }
    if (want("flip")) { // lock, looking 120 degrees left, one knock. See regressions.cpp for one that outruns the motor.
        Rig r; r.fly(4); r.fly(3, order(Mode::ANGLE, 4, 0, 0, 0, -120 * D)); r.fly(.5, order(Mode::HOLD, 7, 4, 0, 0, 0)); const double h = r.plant.heading(); double worst = 0;
        r.plant.outside[2] = 420; for (int i = 0; i < 120; i++) r.step(); r.plant.outside[2] = 0; 
        r.fly(8, order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0), [&] { worst = std::fmax(worst, fabs(wrap(r.plant.heading() - h))); });
        check("a knock in lock mode does not turn the camera to the other side", worst < 60 * D, worst / D);
        check("and it ends near the old heading", fabs(wrap(r.plant.heading() - h)) < 30 * D, wrap(r.plant.heading() - h) / D);
    }
    if (want("resume")) { // losing the attitude "cancels the target": a rate must not come back by itself
        Rig r; r.fly(4); r.send(order(Mode::RATE, 2, 2, 0, -15 * D, 0, 4.9)); r.run(.3);
        r.tamper = [&](Rig &q) { if (q.t() > 4.4 && q.t() < 4.42) for (auto &g : q.in.imu.gyro) g = int16_t(32760 + (q.tick & 3)); };
        bool lost = false; r.run(4, [&] { lost |= r.state() == Stabiliser_State::CENTRE; }); const double a = r.plant.elevation(); r.run(.4);
        check("attitude was lost", lost); check("a rate does not resume after the attitude was lost", fabs(r.plant.elevation() - a) < 1 * D, (r.plant.elevation() - a) / D);
    }
    if (want("startup")) // limp joints at power-up, inside the stops stock assumes (pitch -131 to +43, roll +-25, yaw +-166)
        for (auto j : {Own::V{0, -110, 0}, Own::V{0, 40, 0}, Own::V{0, 0, 150}, Own::V{20, -80, 120}}) { Rig r; for (int i = 0; i < 3; i++) r.plant.joint[i] = D * j[i]; r.fly(8); char n[90]; snprintf(n, 90, "starts with joints at roll %g pitch %g yaw %g, faults %x", j[0], j[1], j[2], r.out.fault_bits); check(n, r.state() == Stabiliser_State::STABILISE, int(r.state())); }
    if (want("turns")) // follow mode while the vehicle turns, then a heading 40 degrees right of the nose
        for (bool inv : {false, true}) for (double turns : {1., 2.4, 2.6, 3., 3.6, 4., -4.}) {
            Rig r(inv); r.aided = true; const double w = 60 * D, s = fabs(turns) * 2 * M_PI / w;
            r.vehicle = [&](double t) { return Own::Vehicle{{0, 0, std::copysign(w, turns) * std::fmin(std::fmax(t - 5, 0), s)}, {}}; };
            r.fly(7 + s, order(Mode::ANGLE, 7, 3, 0, 0, 0)); const double want_h = wrap(turns * 2 * M_PI + 40 * D); const double said = r.pointing.status().heading_rad;
            r.fly(8, order(Mode::ANGLE, 7, 7, 0, 0, want_h)); char n[120]; snprintf(n, 120, "heading target after %g vehicle turns inverted=%d, reported heading %.0f, error", turns, inv, said / D);
            check(n, fabs(wrap(r.plant.heading() - want_h)) < 3 * D && fabs(said) < 3.2, wrap(r.plant.heading() - want_h) / D);
        }
    if (want("stale-slew")) // the vehicle has turned since the heading was taken, and its heading goes stale during a slew
        for (bool inv : {false, true}) for (double turned : {0., 80., -80.}) {
            Rig r(inv); r.aided = true; r.vehicle = [&](double t) { return Own::Vehicle{{0, 0, turned * D * std::fmin(std::fmax((t - 8) / 4, 0), 1)}, {}}; };
            r.fly(7); r.fly(6, order(Mode::ANGLE, 7, 7, 0, 0, 0)); const double a = r.plant.heading(); double low = 0, high = 0;
            Command c = order(Mode::ANGLE, 7, 7, 0, 0, 50 * D, 4); r.send(c); r.run(.5); r.aided = false; r.run(3, [&] { const double h = wrap(r.plant.heading() - a) / D; low = std::fmin(low, h); high = std::fmax(high, h); });
            char n[120]; snprintf(n, 120, "slew 0 to 50, heading lost on the way, vehicle turned %g, inverted=%d: range %.0f to %.0f, ends", turned, inv, low, high);
            check(n, low > -5 && high < 55, wrap(r.plant.heading() - a) / D);
        }
    if (want("reference")) // heading locked, vehicle turns under it, then its heading messages stop or start
        for (bool inv : {false, true}) for (bool lose : {true, false}) for (double turned : {60., 75., 100., -100.}) {
            Rig r(inv); r.aided = lose; r.vehicle = [&](double t) { return Own::Vehicle{{0, 0, turned * D * std::fmin(std::fmax((t - 9) / 4, 0), 1)}, {}}; };
            r.fly(5); r.fly(1, order(Mode::HOLD, 7, 4, 0, 0, 0)); r.fly(10); const double a = r.plant.heading(); double off = 0; bool level = false; r.aided = !lose;
            r.fly(6, order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0), [&] { off = std::fmax(off, fabs(wrap(r.plant.heading() - a))); level |= r.state() != Stabiliser_State::STABILISE; });
            char n[140]; snprintf(n, 140, "lock, vehicle turned %g, heading messages %s, inverted=%d, left STABILISE %d: camera swings", turned, lose ? "stop" : "start", inv, level);
            check(n, off < 5 * D, off / D);
        }
    return failures != 0;
}
