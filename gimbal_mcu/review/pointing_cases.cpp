// Pointing with awkward inputs. FAIL is a finding.
#include "rig.h"
int main(int argc, char **argv) {
    Rig::stock = argc > 1 && !strcmp(argv[1], "stock"); // stock's own law, for comparison
    for (bool inv : {false, true}) { // heading goes stale and returns while the vehicle turns
        Rig r(inv); r.aided = true; r.vehicle = [](double t) { return Own::Vehicle{{0, 0, 20 * D * std::sin(.5 * t)}, {}}; }; r.fly(5); r.fly(4, order(Mode::ANGLE, 7, 7, 0, 0, 20 * D)); double fast = 0, last = r.plant.heading();
        auto watch = [&] { const double h = r.plant.heading(); fast = std::fmax(fast, fabs(wrap(h - last)) * 4000); last = h; };
        for (int i = 0; i < 6; i++) { r.aided = false; r.fly(.7, order(Mode::ANGLE, 7, 7, 0, 0, 20 * D), watch); r.aided = true; r.fly(2.5, order(Mode::ANGLE, 7, 7, 0, 0, 20 * D), watch); }
        check("heading link flapping: camera speed deg/s", fast < 40 * D, fast / D); r.fly(3, order(Mode::ANGLE, 7, 7, 0, 0, 20 * D)); check("ends on the heading", fabs(wrap(r.plant.heading() - 20 * D)) < 1 * D, r.plant.heading() / D); }
    { // demand jumps every 100 ms
        Rig r; r.aided = true; r.fly(4); std::mt19937 g(4); std::uniform_real_distribution<double> u(-1, 1); double fast = 0, level = 0; for (int i = 0; i < 300; i++) { const bool e = u(g) > 0; r.send(order(Mode::ANGLE, 7, e ? 7 : 3, .4 * u(g), -45 * D + 60 * D * u(g), 2.3 * u(g))); for (int k = 0; k < 395; k++) { r.step(); for (double w : r.plant.rate) fast = std::fmax(fast, fabs(w)); } }
        check("random targets at 10 Hz: joint speed deg/s", fast < 200 * D, fast / D); check("no fault", r.out.fault_bits == 0 && r.state() == Stabiliser_State::STABILISE, r.out.fault_bits); (void)level; }
    for (double rate : {100., 200., 300.}) { Rig r; r.vehicle = [=](double t) { const double a = std::fmin(std::fmax(t - 5, 0), 90 / rate); return Own::Vehicle{{0, 0, rate * D * a}, {}}; }; r.fly(4); r.fly(.9, order(Mode::HOLD, 4, 4, 0, 0, 0)); const double h = r.plant.heading(); r.fly(3); char n[80]; snprintf(n, 80, "yaw lock through a 90 deg vehicle turn at %g deg/s, error", rate); check(n, fabs(wrap(r.plant.heading() - h)) < 3 * D && !r.out.fault_bits, wrap(r.plant.heading() - h) / D); }
    { Rig r; r.fly(4); r.fly(2, order(Mode::ANGLE, 2, 2, 0, -40 * D, 0)); r.tamper = [](Rig &q) { if (q.t() > 6 && q.tick % 50 < 15) q.in.imu_valid = false; }; double w = 0; r.vehicle = [](double t) { if (t < 6) t = 6; return Own::Vehicle{{5 * D * std::sin(3 * (t - 6)), 5 * D * std::sin(4 * (t - 6)), 0}, {}}; }; r.fly(1, order(Mode::ANGLE, 2, 2, 0, -40 * D, 0)); r.fly(4, order(Mode::ANGLE, 2, 2, 0, -40 * D, 0), [&] { w = std::fmax(w, fabs(r.plant.elevation() + 40 * D)); }); check("30 % of IMU reads lost in 3.75 ms bursts, error deg", w < 2 * D && !r.out.fault_bits, w / D); }
    for (bool inv : {false, true}) { // flight rule: pauses while the vehicle swings at 40 deg/s.
        const auto swing = [](double t) { return Own::Vehicle{{0, 20 * D * std::sin(2 * t), 0}, {}}; };
        for (int ms : {6, 11, 30, 49}) { Rig r(inv); r.vehicle = swing; r.fly(4); r.step(); while (r.tick % 4 != 1) r.step(); r.pause(ms); const double t0 = r.t(); double off = 0, worst = 0; bool driven = false;
            r.fly(3, order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0), [&] { const double e = fabs(r.plant.elevation()); worst = std::fmax(worst, e); if (r.out.enabled_axes == ALL_AXES && r.out.state == State::ACTIVE) driven = true; else { off = r.t() - t0; if (driven) off = 99; } });
            char n[90]; snprintf(n, 90, "%d ms pause in flight: drives back within 25 ms, s", ms); check(n, r.out.state == State::ACTIVE && off > .01 && off < .025, off);
            snprintf(n, 90, "%d ms pause in flight: pitch moved less than 3 deg", ms); check(n, worst < 3 * D, worst / D); }
        { Rig r(inv); r.vehicle = swing; r.fly(4); for (int i = 0; i < 20; i++) { r.fly(2); r.pause(11); } r.fly(1); check("an 11 ms pause every 2 s is no fault", r.out.state == State::ACTIVE, r.out.fault_bits); }
        { Rig r(inv); r.fly(4); int n = 0; for (; n < 60 && r.out.state == State::ACTIVE; n++) { r.pause(11); r.fly(.1); } check("11 ms pauses 10 times per second end in a fault", r.out.fault_bits == fault_bit(Fault::DEADLINE_MISSED) && n < 15, n); check("with the drives off", r.out.enabled_axes == 0, r.out.enabled_axes); }
        { Rig r(inv); r.fly(4); r.pause(52); r.fly(.1); check("a 52 ms pause is a fault", r.out.fault_bits != 0 && r.out.enabled_axes == 0, r.out.fault_bits); }
        { Rig r(inv, Timing_Rule::BENCH); r.fly(4); r.pause(3); r.fly(.1); check("bench rule: a 3 ms pause is a fault", r.out.fault_bits != 0 && r.out.enabled_axes == 0, r.out.fault_bits); } }
    { Rig r; r.fly(20); double w = 0; r.vehicle = [](double) { return Own::Vehicle{{0, 0, 0}, {.9, 0, 0}}; }; r.fly(20, order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0), [&] { w = std::fmax(w, fabs(r.plant.elevation())); }); check("20 s of 0.9 g forward, camera pitch error deg", w < 3 * D, w / D); }
    for (bool aid : {false, true}) { Rig r; r.aided = aid; r.fly(20); double w = 0; r.vehicle = [](double t) { return Own::Vehicle{{0, 0, 0}, {.3 * std::fmin(1., std::fmax(0., t - 21)), 0, 0}}; }; r.fly(12, order(Mode::KEEP_ALIVE, 0, 0, 0, 0, 0), [&] { w = std::fmax(w, fabs(r.plant.elevation())); }); check(aid ? "10 s of 0.3 g forward with the vehicle's attitude, camera pitch error deg" : "10 s of 0.3 g forward without it, camera pitch error deg", w < 1 * D, w / D); }
    return failures != 0;
}
