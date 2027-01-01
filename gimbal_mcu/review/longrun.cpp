// longrun HOURS: the vehicle orbits at 20 deg/s in follow mode, then a heading is held. Shows float32 wear.
#include "rig.h"
int main(int, char **v) {
    const double hours = atof(v[1]); Rig r; r.aided = true; const double turn_s = hours * 3600, w = 20 * D; r.plant.gyro_bias = {.3 * D, .2 * D, -.3 * D};
    r.vehicle = [&](double t) { const double a = std::fmin(std::fmax(t - 5, 0), turn_s); return Own::Vehicle{{0, 0, std::remainder(w * a, 2 * M_PI)}, {}}; };
    Command c = order(Mode::ANGLE, 7, 3, 0, -20 * D, 0, 2); double worst = 0; r.fly(8, c);
    while (r.t() < 5 + turn_s) r.fly(1, c, [&] { worst = std::fmax(worst, std::fmax(fabs(r.plant.roll()), fabs(r.plant.elevation() + 20 * D))); });
    printf("%g h: orbit worst level error %.3f deg, faults %x, state %d\n", hours, worst / D, r.out.fault_bits, int(r.state()));
    const double target = r.plant.heading() + 40 * D; c = order(Mode::ANGLE, 7, 7, 0, -20 * D, wrap(target), 2); r.fly(40, c); double e = 0, v2 = 0, w2 = 0; long n = 0;
    r.fly(10, c, [&] { e = std::fmax(e, fabs(wrap(r.plant.heading() - target))); v2 += r.volts[2] * r.volts[2]; w2 += r.plant.rate[2] * r.plant.rate[2]; n++; });
    printf("heading worst %.3f deg, yaw joint rms %.3f deg/s, volts rms %.3f, heading accepted %d\n", e / D, sqrt(w2 / n) / D, sqrt(v2 / n), int(r.last));
    check("heading hold is as quiet as fresh", sqrt(w2 / n) / D < .5 && e < .3 * D, sqrt(w2 / n) / D); return failures;
}
