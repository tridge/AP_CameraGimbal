// Estimator alone: synthetic samples in firmware axes at 1 kHz with exact truth.
#include "rig.h"
#include <random>
struct Est { static inline bool stock = false; Attitude_Estimator e; std::mt19937 rnd{3}; std::normal_distribution<double> n; double p = 0, r = 0; // true pitch, roll
    Est() { e.set_stock(stock); e.reset(); }
    void step(double ax, double ay, double az, double gx = 0, double gy = 0, double gz = 0, float dt = 1e-3f) { e.update({float(ax), float(ay), float(az)}, {float(gx), float(gy), float(gz)}, dt, nullptr); }
    void level(int ms, double gx = 0, double gy = 0, double gz = 0, double noise = 0) { for (int i = 0; i < ms; i++) step(noise * n(rnd), noise * n(rnd), 1 + noise * n(rnd), gx, gy, gz); }
    double err() const { return std::hypot(e.attitude().pitch_rad - p, e.attitude().roll_rad - r) / D; } };
int main(int argc, char **argv) {
    const bool brief = argc > 1 && !strcmp(argv[1], "short"); // no day-long runs, for the mutation run
    Est::stock = argc > 1 && !strcmp(argv[1], "stock"); // stock's own law, for comparison
    { Est s; s.level(20000); double w = 0; for (int i = 0; i < 120000; i++) { s.step(std::tan(17 * D), 0, 1); w = std::fmax(w, s.err()); } check("120 s coordinated 17 deg turn without aid, error deg", w < 2, w); check("and reported degraded", s.e.degraded(), s.e.degraded()); s.level(3000); check("sure again 3 s after that turn, error deg", s.e.valid() && !s.e.degraded() && s.err() < 1, s.err()); }
    { Est s; s.level(20000); double w = 0; bool lost = false; for (int i = 0; i < 90000; i++) { s.step(1, 0, 1, 0.3 * D); w = std::fmax(w, s.err()); lost |= !s.e.valid(); } check("90 s of 45 deg turn keeps a usable attitude", !lost, w); s.level(3000); check("usable again 3 s after the turn", s.e.valid() && s.err() < 2, s.err()); }
    { Est s; double w = 0; for (int i = 0; i < 9000; i++) { s.step(0, .5, 1); } check("power-up during 0.5 g take-off: invalid or degraded while wrong", !s.e.valid() || s.e.degraded() || s.err() < 5, s.err()); (void)w; }
    { Est s; double w = 0; for (int i = 0; i < 9000; i++) { s.step(0, .3, 1); } check("power-up during 0.3 g acceleration: invalid or degraded while wrong", !s.e.valid() || s.e.degraded() || s.err() < 5, s.err()); s.level(5000); check("and sure once at rest, error deg", s.e.valid() && !s.e.degraded() && s.err() < 1, s.err()); }
    { Est s; s.level(20000); double w = 0; for (int i = 0; i < 60000; i++) { s.step(.5 * std::sin(i * .9), .5 * std::sin(i * 1.1), 1 + .8 * std::sin(i * .7)); w = std::fmax(w, s.err()); } check("vibration 0.8 g at 110 to 175 Hz", w < 1 && s.e.valid(), w); }
    { Est s; s.level(20000); double w = 0; for (int i = 0; i < 20000; i++) { const double v = 1 + 3 * std::sin(i * .9); s.step(0, 0, v); w = std::fmax(w, s.err()); } check("vibration 3 g on z", w < 1, w); }
    { Est s; bool bad = false; for (int i = 0; i < 9000; i++) { s.step(0, 0, 1); bad |= i > 1000 && (!s.e.valid() || s.e.degraded()); } check("power-up at rest is sure within 1 s", !bad, bad); }
    for (double g : {.97, .98, 1.02, 1.03}) { Est s; for (int i = 0; i < 60000; i++) s.step(0, 0, g); char n[80]; snprintf(n, 80, "accelerometer that reads %.2f g at rest: sure within 60 s", g); check(n, s.e.valid() && !s.e.degraded(), s.e.degraded()); }
    { Est s; s.level(600000, 2 * D); check("2 deg/s gyro bias, 10 min", s.err() < .3, s.err()); s.level(600000, 4 * D); check("4 deg/s bias (limit 3.5), 10 min", s.err() < 3, s.err()); }
    { Est s; s.level(20000); for (int i = 0; i < 600; i++) s.step(0, std::sin(1.0), std::cos(1.0)); const double e0 = s.err(); s.level(5000); check("accelerometer stuck 57 deg off for 0.6 s", s.err() < 2, s.err()); printf("   peak %.1f\n", e0); }
    { Est s; s.level(20000); double w = 0; s.step(0, 0, 1, 0, 0, 0, .0099f); s.step(0, 0, 1, 0, 0, 0, 0); s.step(0, 0, 1, 1, 1, 1, 1e-6f); s.level(100); check("odd dt", s.e.valid() && s.err() < .1, w); }
    { Est s; for (double a : {45., 89., 90., 91., 135., 180., -90., -179.}) { Est q; q.p = std::remainder(a * D, 2 * M_PI); for (int i = 0; i < 300; i++) q.step(0, std::sin(a * D), std::cos(a * D)); double d = fabs(wrap(q.e.attitude().pitch_rad - q.p)) / D; char n[60]; snprintf(n, 60, "start at pitch %g", a); check(n, d < .5 && q.e.valid(), d); }
      for (double a : {45., 80., 89.5, 90., 100.}) { Est q; for (int i = 0; i < 300; i++) q.step(-std::sin(a * D), 0, std::cos(a * D)); double want = a > 90 ? 180 - a : a; char n[60]; snprintf(n, 60, "start at roll %g finite", a); check(n, std::isfinite(q.e.attitude().roll_rad) && std::isfinite(q.e.attitude().pitch_rad) && fabs(q.e.attitude().roll_rad / D - want) < .7, q.e.attitude().roll_rad / D); } }
    { Est s; s.level(20000); for (float d : {1e-40f, 1e-38f, 1e-44f}) for (int i = 0; i < 1000; i++) s.e.update({d, -d, 1}, {d, d, d}, 1e-3f, nullptr); check("denormals", s.e.valid() && s.err() < .1, s.err()); s.e.update({NAN, 0, 1}, {0, 0, 0}, 1e-3f, nullptr); check("NaN resets", !s.e.valid()); s.level(1000); check("recovers", s.e.valid()); s.e.update({INFINITY, 0, 1}, {0, 0, 0}, 1e-3f, nullptr); s.level(1000); check("recovers after inf", s.e.valid() && s.err() < .1); }
    if (!brief) { Est s; s.level(1000); s.level(86400000, .5 * D, -.3 * D, .2 * D, .02); check("24 h of bias and noise, deg", s.err() < .3 && s.e.valid(), s.err()); const auto b = s.e.bias_rads(); check("bias learned", fabs(b.x / D + .5) < .1, b.x / D); }
    if (!brief) { Est s; s.level(1000); double y = 0; for (int i = 0; i < 86400000; i++) { y += .35e-3; s.step(0, 0, 1, 0, 0, .35); } check("24 h turning at 20 deg/s, yaw error deg (integration only)", fabs(wrap(s.e.attitude().yaw_rad - y)) < 5 * D, wrap(s.e.attitude().yaw_rad - y) / D); }
    return failures != 0;
}
