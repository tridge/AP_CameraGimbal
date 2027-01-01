// Host checks of the portable driver logic. Exits non-zero on the first failure.
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "../../../drivers/recovery.h"
#include "../../../drivers/byte_queue.h"
#include "../../../drivers/heater_control.h"
#include "../../../drivers/supervisor.h"

#define CHECK(x) \
    do { \
        if (!(x)) { \
            std::printf("line %d: %s\n", __LINE__, #x); \
            std::exit(1); \
        } \
    } while (0)

using namespace Gimbal;

static const Heater_Limits LIMITS = {55, 8, 72, -35, 100000, 1000000, 5000000, 1200};

struct Heater_Run {
    Heater_Control heater;
    uint64_t now = 1000000;
    int16_t raw = 0;
    uint16_t step(float degc, uint64_t age = 1000, bool valid = true, bool change = true)
    {
        now += 20000;
        raw += change;
        return heater.update(now, now - age, raw, degc, valid);
    }
};

static void heater_checks()
{
    Heater_Run r;
    r.heater.init(LIMITS);
    CHECK(r.step(20) == 1200);
    CHECK(r.step(54) > 0 && r.step(54) < 1200);
    CHECK(r.step(62.9f) == 0 && r.heater.state() == Heater_State::REGULATING);
    CHECK(r.step(63) == 0 && r.heater.state() == Heater_State::OVER_TEMPERATURE);
    for (int i = 0; i < 1000; i++) {
        CHECK(r.step(20) == 0);  // latched
    }
    // The absolute limit wins over a high setpoint.
    Heater_Limits hot = LIMITS;
    hot.setpoint_degc = 65;
    r.heater.init(hot);
    CHECK(r.step(71.9f) == 0 && r.heater.state() == Heater_State::REGULATING);
    CHECK(r.step(72) == 0 && r.heater.state() == Heater_State::OVER_TEMPERATURE);

    // Every kind of sensor failure turns it off at once and holds it off for 5 s.
    for (int kind = 0; kind < 5; kind++) {
        r.heater.init(LIMITS);
        CHECK(r.step(20) > 0);
        uint16_t out = 1;
        if (kind == 0) out = r.step(20, 100001);
        if (kind == 1) out = r.step(20, 1000, false);
        if (kind == 2) out = r.step(-40);
        if (kind == 3) out = r.step(NAN);
        if (kind == 4) out = r.heater.update(r.now, r.now + 1, ++r.raw, 20, true);  // future
        CHECK(out == 0 && r.heater.state() == Heater_State::SENSOR_FAILED);
        int steps = 0;
        while (r.step(20) == 0) {
            CHECK(++steps < 300);
        }
        CHECK(steps == 249);
    }
    // Frozen raw readings
    r.heater.init(LIMITS);
    int steps = 0;
    while (r.step(20, 1000, true, false) > 0) {
        CHECK(++steps < 60);
    }
    CHECK(steps == 51 || steps == 50);
}

static void supervisor_checks()
{
    for (int missing = 0; missing < 8; missing++) {
        Supervisor s;
        Progress p{0xFFFFFFF0U, 0xFFFFFFF0U, 0, false};  // counters wrap during the run
        s.init({40, 40, 7, 1000000}, p, 0);
        int feeds = 0, healthy = 0;
        for (uint64_t now = 20000; now <= 2000000; now += 20000) {
            p.control_ticks += missing & 1 ? 39 : 80;
            p.sensor_reads += missing & 2 ? 39 : 80;
            p.main_steps = missing & 4 ? 5 : 7;
            const Verdict v = s.check(p, now);
            feeds += v.feed;
            healthy += v.became_healthy;
        }
        CHECK(feeds == (missing ? 0 : 100));
        CHECK(healthy == (missing ? 0 : 1));
    }
}

static void recovery_checks()
{
    Recovery r{};
    int restarts = 0;
    for (uint64_t now = 1000; now < 10000000; now += 1000) {  // never comes back
        restarts += r.step(true, now);
    }
    CHECK(restarts == 15 && r.restarts() == 15 && r.health() == Link_Health::FAILED);
    CHECK(!r.step(false, 10500000) && r.health() == Link_Health::FAILED);
    CHECK(!r.step(false, 11000000) && r.health() == Link_Health::WORKING);
    Recovery one{};
    CHECK(one.step(true, 1000) && !one.step(true, 2000) && !one.step(false, 3000));
    CHECK(one.health() == Link_Health::RECOVERING);
    CHECK(!one.step(false, 1002000) && one.health() == Link_Health::WORKING);
}

static void disturbed_checks()
{
    Supervisor s;
    s.init({1, 1, 1, 100}, {0, 0, 0, false}, 0);
    for (uint32_t i = 1; i < 50; i++) {
        const Verdict v = s.check({i, i, 1, true}, i * 20);
        CHECK(v.feed && !v.became_healthy);
    }
}

static void queue_checks()
{
    static Byte_Queue<8> q;
    uint8_t in[8] = {1, 2, 3, 4, 5, 6, 7, 8}, out[8];
    for (int i = 0; i < 100; i++) {
        CHECK(q.push(in, 5) && !q.push(in, 4) && q.used() == 5);
        CHECK(q.push(in + 5, 3) && q.space() == 0);
        CHECK(q.pop(out, 8) == 8 && q.pop(out, 8) == 0);
        for (int j = 0; j < 8; j++) {
            CHECK(out[j] == in[j]);
        }
        CHECK(q.push(in, 3) && q.pop(out, 8) == 3);
    }
}

int main()
{
    heater_checks();
    supervisor_checks();
    recovery_checks();
    disturbed_checks();
    queue_checks();
}
