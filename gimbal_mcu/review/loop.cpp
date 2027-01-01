// Closed loop on the independent plant. Truth is the lens direction in the world.
#include "rig.h"
int main() {
    for (int inv = 0; inv < 2; inv++) for (int aided = 0; aided < 2; aided++) {
        Rig r(inv); r.aided = aided; char n[120];
        // heading 30, flying with motion in all axes after 5 s
        r.vehicle = [](double t) { const double a = std::fmin(std::fmax(t - 5, 0), 1); return Own::Vehicle{{a * 6 * D * std::sin(5 * t), a * 5 * D * std::sin(7 * t + 1), 30 * D + a * 12 * D * std::sin(2 * t)}, {}}; };
        r.fly(4); 
        auto name = [&](const char *w) { snprintf(n, sizeof n, "%s inverted=%d aided=%d", w, inv, aided); return n; };
        check(name("reaches STABILISE"), r.state() == Stabiliser_State::STABILISE, int(r.state()));
        check(name("mount"), int(r.pointing.status().mount) == 1 + inv);
        double er = 0, ep = 0, ey = 0;
        for (double pitch : {0., inv ? -15. : -40., 15.})  // an inverted gimbal can look down only 25 degrees
            {
            Command c = order(Mode::ANGLE, 7, aided ? 7 : 3, 0, pitch * D, aided ? 75 * D : 20 * D);
            r.fly(3, c); double y0 = r.plant.heading();
            r.fly(3, c, [&] { er = std::fmax(er, fabs(r.plant.roll())); ep = std::fmax(ep, fabs(r.plant.elevation() - pitch * D)); ey = std::fmax(ey, fabs(wrap(r.plant.heading() - (aided ? 75 * D : y0)))); });
            check(name("accepted"), r.last == Command_Result::ACCEPTED, int(r.last));
            const auto &s = r.pointing.status();
            check(name("reported pitch is the truth"), fabs(s.angle_rad[PITCH] - r.plant.elevation()) < 1 * D, s.angle_rad[PITCH] / D);
            if (aided) check(name("reported heading is the truth"), s.heading_valid && fabs(wrap(s.heading_rad - r.plant.heading())) < 2 * D, s.heading_rad / D);
        }
        check(name("roll error deg"), er < 1 * D, er / D); check(name("pitch error deg"), ep < 1 * D, ep / D);
        if (aided) check(name("heading error deg"), ey < 2 * D, ey / D);
        r.vehicle = [](double) { return Own::Vehicle{{0, 0, 30 * D}, {}}; }; 
        r.fly(4, order(Mode::ANGLE, 7, 3, 0, 0, 40 * D)); // yaw right 40 from the nose
        check(name("joint yaw right"), fabs(wrap(r.plant.heading() - 70 * D)) < 2 * D, r.plant.heading() / D);
        r.fly(2, order(Mode::ANGLE, 1, 1, 10 * D, 0, 0)); 
        check(name("picture rolls right"), fabs(r.plant.roll() - 10 * D) < 1 * D, r.plant.roll() / D);
        r.fly(2, order(Mode::ANGLE, 1, 1, 0, 0, 0));
        const double h0 = r.plant.heading(), e0 = r.plant.elevation(), q0 = r.plant.roll();
        r.fly(1, order(Mode::RATE, 4, 4, 0, 0, 20 * D)); check(name("yaw rate right"), wrap(r.plant.heading() - h0) > 10 * D, wrap(r.plant.heading() - h0) / D);
        r.fly(1, order(Mode::RATE, 2, 2, 0, -20 * D, 0)); check(name("pitch rate down"), r.plant.elevation() - e0 < -10 * D, (r.plant.elevation() - e0) / D);
        r.fly(.5, order(Mode::RATE, 1, 1, 10 * D, 0, 0)); check(name("roll rate right"), r.plant.roll() - q0 > 2 * D, (r.plant.roll() - q0) / D);
        check(name("no faults"), r.out.fault_bits == 0 && r.pointing.status().sensor_faults == 0, r.out.fault_bits);
    }
    // a reversed motor: joint angle when the drive is cut, for starts on either side of neutral
    for (int a = 0; a < 3; a++) for (double from : {-3., 3., -20., 20.}) {
        Rig r; r.plant.joint[a] = from * D; r.plant.flip[a] = -1; double at = NAN; 
        r.run(3, [&] { if (std::isnan(at) && r.out.fault_bits) at = r.plant.joint[a]; });
        char n[100]; snprintf(n, sizeof n, "reversed motor axis %d from %g faults %x sensor %x", a, from, r.out.fault_bits, r.pointing.status().sensor_faults);
        check(n, r.out.fault_bits && fabs(at / D - from) < 15, at / D);
    }
    return failures != 0;
}
