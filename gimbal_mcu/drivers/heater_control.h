// IMU heater control with independent cut-offs. Portable, no hardware access.
#pragma once

#include <stdint.h>

namespace Gimbal {

struct Heater_Limits {
    float setpoint_degc;
    float over_setpoint_degc;   // cut off this far above the setpoint
    float absolute_degc;        // and never above this
    float minimum_degc;         // colder readings are treated as a sensor failure
    uint32_t stale_us;          // longest age of a reading
    uint32_t unchanged_us;      // longest time with identical raw readings
    uint32_t recovery_us;       // good readings needed after a sensor failure
    uint16_t full_scale;        // on-time counts for 100 percent
};

enum class Heater_State : uint8_t { OFF, REGULATING, SENSOR_FAILED, OVER_TEMPERATURE };

class Heater_Control {
public:
    void init(const Heater_Limits &limits);

    // Call at a steady rate. Returns on-time counts, 0 when off. Over-temperature
    // latches until init(). A sensor failure clears after recovery_us of good readings.
    uint16_t update(uint64_t now_us, uint64_t sample_us, int16_t raw, float degc, bool valid);

    Heater_State state() const { return state_; }

private:
    Heater_Limits limits_;
    uint64_t changed_us_;
    uint64_t failed_us_;
    float integral_;
    int16_t last_raw_;
    bool seen_;
    Heater_State state_;
};

}  // namespace Gimbal
