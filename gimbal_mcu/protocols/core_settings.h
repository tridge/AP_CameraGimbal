// The controller's real settings, offered through the 6B/61 and 6B/62 messages.
// With adapter.h, the only protocol files that know the core's records.
#pragma once

#include "../core/controller.h"
#include "link.h"

namespace Gimbal {
namespace Protocol {

// What the port keeps in flash, with its own checksum. Degrees, as shown to users.
struct Stored_Settings {
    static constexpr uint32_t LAYOUT = 1;
    uint32_t layout;
    float rate_max_degs[AXES];
    float accel_max_degss[AXES];
};

class Settings_Storage {
public:
    // Returns true only once the record would survive a power loss.
    virtual bool save(const Stored_Settings &settings) = 0;

protected:
    ~Settings_Storage() = default;
};

// Speed and acceleration limits can be lowered from the compiled profile, never raised
// beyond it. Travel and gains belong to the tested profile and are read only.
// A change is applied with Controller::init(), which erases the controller's state. It is
// therefore refused while the controller is active, in fault or updating, so a write
// cannot release a drive or clear a fault.
class Core_Settings : public Settings_Port {
public:
    Core_Settings(Controller &controller, const Profile &profile, const Gain_Set &gains,
                  Settings_Storage &storage);

    // Initialises the controller. Stored values that do not fit this build are ignored
    // as a whole and the compiled ones are used.
    Config_Error begin(const Stored_Settings *stored);

    Profile profile() const { return build(current_); }  // with the settings in use

    uint8_t count() const override;
    bool read(uint8_t index, apcam_gmcu_param &out) const override;
    apcam_gmcu_result write(uint8_t index, float value) override;
    bool failed() const override { return failed_; }

private:
    bool valid(const Stored_Settings &settings) const;
    Profile build(const Stored_Settings &settings) const;

    Controller &controller_;
    Profile profile_;
    Gain_Set gains_;
    Settings_Storage &storage_;
    Stored_Settings default_{};
    Stored_Settings current_{};
    uint8_t axes_[AXES]{};
    uint8_t axis_count_{};
    bool failed_{};
    bool in_storage_{};  // current_ is what storage holds
};

}  // namespace Protocol
}  // namespace Gimbal
