// Deterministic timing experiment for the encoder attitude observer.
// A perfectly stabilised camera points north. Only the vehicle moves.
// The IMU and joint readings are current, with no sensor noise.
#include "encoder_attitude.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

using Observer = Gimbal::Encoder_Attitude;
using Vector = Observer::Vector;

constexpr double DEG = 0.017453292519943295;
constexpr double G = 9.80665;

struct Scenario {
    const char *name;
    int attitude_lag_ms;
    int transport_ms;
    int velocity_lag_ms;
    bool predict;
    bool retag_velocity;
    bool unknown_lag = false; // only transport delay is known to the receiver
};

struct Result {
    double roll_squared;
    double pitch_squared;
    double peak_roll;
    unsigned navigation;
    unsigned count;

    double roll_rms() const { return sqrt(roll_squared/count); }
    double pitch_rms() const { return sqrt(pitch_squared/count); }
};

// Roll oscillation of 20 degrees at 0.2 Hz. The joint cancels the
// vehicle roll exactly. Acceleration is 0.25 g north at 0.3 Hz.
static Result simulate(const Scenario &s)
{
    constexpr double W = 0.2 * 360 * DEG;
    constexpr double F = 0.3 * 360 * DEG;
    Observer observer;
    Result result{};
    const int start = 1000; // leave room for samples before the first tick
    for (int ms = start; ms <= start+90000; ms++) {
        const double t = ms * 0.001;
        const uint64_t now = 1000ULL*ms;
        const Vector force{0, float(0.25*sin(F*t)), 1};
        assert(observer.integrate(now, {}, force));
        if ((ms-start)%100 == 0) {
            const int send = ms - s.transport_ms;
            const int att = send - s.attitude_lag_ms;
            const double half = 10*DEG*sin(W*att*0.001);
            const float q[] = {float(cos(half)),float(sin(half)),0,0};
            const float j[] = {float(-20*DEG*sin(W*t)),0,0};
            const Vector w{float(20*DEG*W*cos(W*att*0.001)),0,0};
            const int stamp = s.unknown_lag ? send : att;
            assert(observer.update_a8(1000ULL*stamp, q, j, false, s.predict ? &w : nullptr));
            if (s.velocity_lag_ms >= 0) {
                // A 5 Hz position/velocity source paired with 10 Hz attitude.
                const int fix = send - s.velocity_lag_ms - (ms-start)%200;
                const float north = float(-0.25*G*cos(F*fix*0.001)/F);
                const int epoch = s.unknown_lag ? fix + s.velocity_lag_ms : fix;
                const uint64_t fix_us = 1000ULL*(s.retag_velocity ? send : epoch);
                const bool accepted = observer.update_velocity_ned(fix_us, {north,0,0});
                assert(accepted == (s.retag_velocity || (ms-start)%200 == 0));
            }
        }
        assert(observer.valid());
        if (ms <= start+30000) {
            continue;
        }
        const Observer::Angles e = observer.attitude();
        const double roll = double(e.roll_rad)/DEG, pitch = double(e.pitch_rad)/DEG;
        result.roll_squared += roll*roll;
        result.pitch_squared += pitch*pitch;
        result.peak_roll = fmax(result.peak_roll, fabs(roll));
        result.navigation += observer.mode() == Observer::Mode::NAVIGATION_AIDED;
        result.count++;
    }
    printf("%-22s %7.4f %7.4f %7.4f %6.2f\n", s.name, result.roll_rms(),
           result.peak_roll, result.pitch_rms(), result.navigation*100.0/result.count);
    return result;
}

int main()
{
    puts("case                   rollRMS rollMax pitchRMS navPct");
    const auto ideal = simulate({"reference", 0, 0, -1, false, false});
    const auto transport = simulate({"transport35", 0, 35, -1, false, false});
    const auto lag = simulate({"estimator35", 35, 0, -1, false, false});
    const auto both = simulate({"estimator35+link40", 35, 40, -1, false, false});
    const auto partial = simulate({"predictLinkOnly", 35, 40, -1, true, false, true});
    const auto predicted = simulate({"predicted75", 35, 40, -1, true, false});
    const auto fresh = simulate({"velocity5Hz", 0, 0, 0, false, false});
    const auto stale = simulate({"velocity5Hz+lag75", 0, 0, 75, false, false});
    const auto unknown = simulate({"velocityLagUnknown", 0, 0, 75, false, false, true});
    const auto repeated = simulate({"retagged5Hz", 0, 0, 0, false, true});
    simulate({"all+link35", 0, 35, 0, false, false});
    assert(ideal.peak_roll < 0.001);
    assert(transport.roll_rms() > 0.01 && both.roll_rms() > transport.roll_rms());
    assert(fabs(transport.roll_rms()-lag.roll_rms()) < 1e-6);
    assert(predicted.roll_rms() < partial.roll_rms() && partial.roll_rms() < both.roll_rms());
    assert(unknown.pitch_rms() > 0.1);
    assert(predicted.roll_rms() < both.roll_rms()*0.1);
    assert(fresh.navigation == fresh.count && stale.navigation == stale.count);
    assert(fresh.pitch_rms() < 0.001 && stale.pitch_rms() < 0.001);
    assert(repeated.pitch_rms() > 0.01);
    assert(repeated.navigation < fresh.navigation);
}
