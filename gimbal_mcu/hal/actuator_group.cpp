#include "actuator_group.h"

namespace Gimbal {

bool Actuator_Group::init(const Actuator (&drives)[AXIS_COUNT])
{
    *this = Actuator_Group{};
    bool usable = true;
    for (const Actuator &drive : drives) {
        if (!drive.ops) {
            continue;
        }
        if (drive.ops->inhibit) {
            usable = drive.ops->inhibit(drive.context) == Status::OK && usable;
        }
        usable = usable && drive.ops->describe && drive.ops->inhibit && drive.ops->enable &&
                 drive.ops->apply && drive.ops->fault;
    }
    if (!usable) {
        return false;  // nothing is fitted, so apply() cannot enable a drive
    }
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        drives_[i] = drives[i];
        if (drives[i].ops) {
            fitted_axes_ |= axis_bit(i);
        }
    }
    return true;
}

bool Actuator_Group::accepts(uint8_t axis, const Axis_Output &demand) const
{
    if (!(fitted_axes_ & axis_bit(axis))) {
        return false;
    }
    const Actuator_Limits limits = drives_[axis].ops->describe(drives_[axis].context);
    if (demand.kind != limits.kind) {
        return false;
    }
    float value = 0.0f;
    switch (demand.kind) {
    case Drive_Kind::TORQUE: value = demand.torque_nm; break;
    case Drive_Kind::ANGULAR_RATE: value = demand.rate_rads; break;
    case Drive_Kind::POSITION: value = demand.position_rad; break;
    case Drive_Kind::VOLTAGE: value = demand.voltage_v; break;
    case Drive_Kind::NONE: return false;
    }
    return value >= limits.demand_min && value <= limits.demand_max;  // false for NaN
}

uint8_t Actuator_Group::inhibit_all()
{
    uint8_t failed = 0;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        if ((fitted_axes_ & axis_bit(i)) &&
            drives_[i].ops->inhibit(drives_[i].context) != Status::OK) {
            failed |= axis_bit(i);
        }
    }
    enabled_axes_ = 0;
    return failed;
}

uint8_t Actuator_Group::apply(const Output &output)
{
    uint8_t failed = 0;
    fault_time_us_ = 0;
    for (uint8_t i = 0; i < AXIS_COUNT; i++) {
        const uint8_t bit = axis_bit(i);
        uint64_t fault_us = 0;
        if ((fitted_axes_ & bit) && drives_[i].ops->fault(drives_[i].context, fault_us) != Status::OK) {
            failed |= bit;
            if (fault_us && (!fault_time_us_ || fault_us < fault_time_us_)) {
                fault_time_us_ = fault_us;
            }
        }
        if ((output.enabled_axes & bit) && !accepts(i, output.axis[i])) {
            failed |= bit;
        }
    }
    for (uint8_t i = 0; i < AXIS_COUNT && !failed; i++) {
        const uint8_t bit = axis_bit(i);
        if (!(fitted_axes_ & bit)) {
            continue;
        }
        const Actuator &drive = drives_[i];
        Status status;
        if (output.enabled_axes & bit) {
            // Load the new demand first so enabling cannot release an old one.
            status = drive.ops->apply(drive.context, output.axis[i]);
            if (status == Status::OK && !(enabled_axes_ & bit)) {
                status = drive.ops->enable(drive.context);
            }
        } else {
            status = drive.ops->inhibit(drive.context);
        }
        if (status != Status::OK) {
            failed |= bit;
        }
    }
    if (failed) {
        return static_cast<uint8_t>(failed | inhibit_all());
    }
    enabled_axes_ = output.enabled_axes;
    return 0;
}

}  // namespace Gimbal
