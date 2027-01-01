#include "core_settings.h"

#include <math.h>
#include <string.h>

#include "../core/units.h"

namespace Gimbal {
namespace Protocol {
namespace {

enum Field : uint8_t { RATE_MAX, ACCEL_MAX, MIN, MAX, CENTRE, KP, KI, KD, FIELD_COUNT };
constexpr float RATE_LOWEST_DEGS = 1.0f;
constexpr float ACCEL_LOWEST_DEGSS = 10.0f;

// Named after the fields of Axis_Profile and Axis_Gains.
const char *const axis_names[AXES] = {"roll_", "pitch_", "yaw_"};
const char *const field_names[FIELD_COUNT] = {"rate_max", "accel_max", "min", "max", "centre", "kp", "ki", "kd"};
const char *const field_units[FIELD_COUNT] = {"deg/s", "deg/s2", "deg", "deg", "deg", "", "", ""};

// Conversion noise would make 60 deg/s exceed a limit shown as 60.
float shown_deg(float angle_rad)
{
    return roundf(deg_from_radians(angle_rad) * 1000.0f) / 1000.0f;
}

bool inside(float value, float low, float high)
{
    return value >= low && value <= high;  // false for NaN
}

}  // namespace

Core_Settings::Core_Settings(Controller &controller, const Profile &profile, const Gain_Set &gains,
                             Settings_Storage &storage)
    : controller_(controller), profile_(profile), gains_(gains), storage_(storage)
{
    default_.layout = Stored_Settings::LAYOUT;
    for (uint8_t i = 0; i < AXES; i++) {
        if (profile.axis[i].present) {
            axes_[axis_count_++] = i;
            default_.rate_max_degs[i] = shown_deg(profile.axis[i].rate_max_rads);
            default_.accel_max_degss[i] = shown_deg(profile.axis[i].accel_max_radss);
        }
    }
    current_ = default_;
}

Config_Error Core_Settings::begin(const Stored_Settings *stored)
{
    in_storage_ = stored && valid(*stored);
    failed_ = stored && !in_storage_;
    current_ = in_storage_ ? *stored : default_;
    return controller_.init(build(current_), gains_);
}

uint8_t Core_Settings::count() const
{
    return static_cast<uint8_t>(axis_count_ * FIELD_COUNT);
}

bool Core_Settings::read(uint8_t index, apcam_gmcu_param &out) const
{
    if (index >= count()) {
        return false;
    }
    const uint8_t axis = axes_[index / FIELD_COUNT];
    const uint8_t field = index % FIELD_COUNT;
    const Axis_Profile &limits = profile_.axis[axis];
    out = apcam_gmcu_param{};
    out.index = index;
    const size_t prefix = strlen(axis_names[axis]);
    memcpy(out.name, axis_names[axis], prefix);
    memcpy(out.name + prefix, field_names[field], strlen(field_names[field]));
    memcpy(out.unit, field_units[field], strlen(field_units[field]));
    const float turn_deg = 360.0f;
    switch (field) {
    case RATE_MAX:
        out.writable = 1;
        out.value = current_.rate_max_degs[axis];
        out.default_value = out.maximum = default_.rate_max_degs[axis];
        out.minimum = RATE_LOWEST_DEGS;
        break;
    case ACCEL_MAX:
        out.writable = 1;
        out.value = current_.accel_max_degss[axis];
        out.default_value = out.maximum = default_.accel_max_degss[axis];
        out.minimum = ACCEL_LOWEST_DEGSS;
        break;
    case MIN:
    case MAX:
    case CENTRE:
        out.value = shown_deg(field == MIN ? limits.min_rad : field == MAX ? limits.max_rad : limits.centre_rad);
        out.default_value = out.value;
        out.minimum = -turn_deg;
        out.maximum = turn_deg;
        break;
    default: {
        const Axis_Gains &gains = gains_.axis[axis];
        out.value = field == KP ? gains.kp : field == KI ? gains.ki : gains.kd;
        out.default_value = out.minimum = out.maximum = out.value;
        break;
    }
    }
    return true;
}

apcam_gmcu_result Core_Settings::write(uint8_t index, float value)
{
    apcam_gmcu_param param;
    if (!read(index, param)) {
        return APCAM_GMCU_UNKNOWN;
    }
    if (!param.writable) {
        return APCAM_GMCU_READ_ONLY;
    }
    if (!inside(value, param.minimum, param.maximum)) {
        return APCAM_GMCU_RANGE;
    }
    const State state = controller_.state();
    if (state == State::ACTIVE || state == State::FAULT || state == State::UPDATE_PENDING) {
        return APCAM_GMCU_BUSY;
    }
    if (value == param.value && in_storage_) {
        return APCAM_GMCU_STORED;
    }
    Stored_Settings next = current_;
    const uint8_t axis = axes_[index / FIELD_COUNT];
    (index % FIELD_COUNT == RATE_MAX ? next.rate_max_degs : next.accel_max_degss)[axis] = value;
    const Profile profile = build(next);
    if (validate_config(profile, gains_, Controller::algorithm()) != Config_Error::NONE) {
        return APCAM_GMCU_RANGE;
    }
    in_storage_ = storage_.save(next);
    failed_ = !in_storage_;
    if (failed_) {
        return APCAM_GMCU_STORAGE;
    }
    current_ = next;
    controller_.init(profile, gains_);
    return APCAM_GMCU_STORED;
}

bool Core_Settings::valid(const Stored_Settings &settings) const
{
    if (settings.layout != Stored_Settings::LAYOUT) {
        return false;
    }
    for (uint8_t i = 0; i < AXES; i++) {
        if (profile_.axis[i].present
                ? !inside(settings.rate_max_degs[i], RATE_LOWEST_DEGS, default_.rate_max_degs[i]) ||
                      !inside(settings.accel_max_degss[i], ACCEL_LOWEST_DEGSS, default_.accel_max_degss[i])
                : settings.rate_max_degs[i] != 0.0f || settings.accel_max_degss[i] != 0.0f) {
            return false;
        }
    }
    return true;
}

Profile Core_Settings::build(const Stored_Settings &settings) const
{
    Profile profile = profile_;
    for (uint8_t i = 0; i < AXES; i++) {
        // An untouched setting keeps the compiled number exactly.
        if (settings.rate_max_degs[i] != default_.rate_max_degs[i]) {
            profile.axis[i].rate_max_rads = radians_from_deg(settings.rate_max_degs[i]);
        }
        if (settings.accel_max_degss[i] != default_.accel_max_degss[i]) {
            profile.axis[i].accel_max_radss = radians_from_deg(settings.accel_max_degss[i]);
        }
    }
    return profile;
}

}  // namespace Protocol
}  // namespace Gimbal
