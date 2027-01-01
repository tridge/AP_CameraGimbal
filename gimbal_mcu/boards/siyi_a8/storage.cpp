// Read-only view of the four stock calibration pages, 0x0807D800 to 0x0807F7FF
// [storage.preserve]. This file holds no flash write, and the only flash driver in the
// image (boot_guard.cpp) takes no address. Records carry no checksum, so every field
// used is checked against its version byte, done mark and range.
#include <math.h>
#include <string.h>

#include "board.h"

namespace Siyi_A8 {

namespace {

struct Record_Layout {
    uint32_t address;
    uint32_t length;
    uint8_t version;
};

// [storage.sys] [storage.foc] [storage.imu] [storage.user_imu]
constexpr Record_Layout LAYOUT[] = {
    {0x0807D800, 0x18, 8},
    {0x0807E000, 0x34, 7},
    {0x0807E800, 0x360, 5},
    {0x0807F000, 0x50, 9},
};

const Record_Layout &layout(Record record)
{
    return LAYOUT[static_cast<uint8_t>(record)];
}

template <typename T> T field(Record record, size_t offset)
{
    T value{};
    record_read(record, offset, &value, sizeof(value));
    return value;
}

}  // namespace

bool record_read(Record record, size_t offset, void *data, size_t length)
{
    const Record_Layout &r = layout(record);
    if (offset > r.length || length > r.length - offset) {
        return false;
    }
    memcpy(data, reinterpret_cast<const void *>(r.address + offset), length);
    return true;
}

bool record_version_ok(Record record)
{
    return field<uint8_t>(record, 0) == layout(record).version;
}

void calibration_load(Calibration &out)
{
    // Aim and done mark for yaw, roll, pitch [foc_record] [angle.zero]
    const bool motor_ok = record_version_ok(Record::MOTOR);
    for (uint8_t i = 0; i < ENCODER_COUNT; i++) {
        const float zero = field<float>(Record::MOTOR, 0x0C + 0x10 * i);
        const uint8_t mark = field<uint8_t>(Record::MOTOR, 0x10 + 0x10 * i);
        const bool ok = motor_ok && mark == 0x1C + 0x10 * i && zero >= 0.0f && zero < 4096.0f;
        out.joint[i] = {ok ? zero : 0.0f, ok};
    }
    const bool imu_ok = record_version_ok(Record::IMU_FACTORY);
    out.imu_factory_present = imu_ok && field<uint8_t>(Record::IMU_FACTORY, 1) == 0x4C &&
                              field<uint8_t>(Record::IMU_FACTORY, 2) == 0x5C;

    // [heater.setpoint]
    const float setting = field<float>(Record::IMU_USER, 0x1C);
    out.heater_setting_valid =
        record_version_ok(Record::IMU_USER) && setting >= -1000.0f && setting <= 1000.0f;
    if (!out.heater_setting_valid || setting <= 0.0f) {
        out.heater_setpoint_degc = 25.0f;
    } else if (setting <= 15.0f) {
        out.heater_setpoint_degc = 40.0f;
    } else if (setting > 25.0f && imu_ok && field<uint8_t>(Record::IMU_FACTORY, 0x350) == 0xA5) {
        out.heater_setpoint_degc = 65.0f;
    } else {
        out.heater_setpoint_degc = 55.0f;
    }
}

}  // namespace Siyi_A8
