// The stabiliser and controller, run by the control interrupt. Everything here is called from
// the main loop, which control can interrupt at any point. Shared records are copied whole
// while control is held back, so each side always sees a complete one.
#pragma once

#include "board.h"
#include "core/pointing.h"
#include "protocols/adapter.h"

namespace Siyi_A8 {

void control_init(const Calibration &calibration, const Gimbal::Profile &profile);

// Hands over the next command. False while the previous one has no result yet.
bool control_command(const Gimbal::Command &command);
void control_vehicle(const Gimbal::Attitude &attitude);

// Takes effect before the next control step, and drops a command that is still waiting.
void control_disarm();
bool control_disarmed();  // that step has been taken

Gimbal::Protocol::Status control_status();

// Between a true answer and control_apply() the controller does not start. False while it
// is active or about to start, and in fault unless that is allowed.
bool control_reserve(bool in_fault = false);
void control_apply(const Gimbal::Profile *changed);  // null: nothing changed

}  // namespace Siyi_A8
