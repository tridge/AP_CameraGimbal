// Read-only view of the four stock calibration pages, 0x0807D800 to 0x0807F7FF
// [storage.preserve]. This file holds no flash write, and neither flash driver in the image
// (boot_guard.cpp, settings_flash.cpp) can be given an address. Records carry no checksum, so every field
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

namespace {

float in_range(Record record, size_t offset, float low, float high, bool &valid)
{
    const float value = field<float>(record, offset);
    if (!(value >= low && value <= high)) {
        valid = false;
        return 0.0f;
    }
    return value;
}

// Raw counts after the axis map, in the order stock applies them: gyro minus table, factory
// delta and user trim (0x0801126C), then a small rotation (0x08011704). Acceleration minus
// offset, times scale. The unit's own record marks say which parts exist.
void load_imu(Calibration &out)
{
    constexpr Record FACTORY = Record::IMU_FACTORY, USER = Record::IMU_USER;
    constexpr float COUNTS = 1000.0f;  // the range stock accepts
    Imu_Record &imu = out.imu;
    imu = {};
    bool valid = out.imu_factory_present;
    constexpr uint32_t TABLE = 55;  // degrees in the older record. Ten hotter ones may follow
    const bool table = field<uint8_t>(FACTORY, 0x34) == 0x7C;
    const bool hot = field<uint8_t>(FACTORY, 0x350) == 0xA5;
    const bool user = record_version_ok(USER);
    const bool user_gyro = user && field<uint8_t>(USER, 1) == 0x8C;
    const bool user_accel = user && field<uint8_t>(USER, 2) == 0x9C;
    for (uint32_t axis = 0; axis < 3; axis++) {
        for (uint32_t degree = 0; degree < GYRO_TABLE_SIZE; degree++) {
            const uint32_t at = degree < TABLE ? 0x38 + 4 * (axis * TABLE + degree)
                                : hot          ? 0x2D8 + 4 * (axis * (GYRO_TABLE_SIZE - TABLE) + degree - TABLE)
                                               : 0x38 + 4 * (axis * TABLE + TABLE - 1);
            imu.gyro_table[degree][axis] = table ? in_range(FACTORY, at, -COUNTS, COUNTS, valid) : 0.0f;
        }
        imu.gyro_offset[axis] = in_range(FACTORY, (table ? 0x2CC : 0x04) + 4 * axis, -COUNTS, COUNTS, valid) +
                                (user_gyro ? in_range(USER, 0x10 + 4 * axis, -COUNTS, COUNTS, valid) : 0.0f);
        imu.accel_offset[axis] = in_range(FACTORY, 0x1C + 4 * axis, -COUNTS, COUNTS, valid) +
                                 (user_accel ? in_range(USER, 0x38 + 4 * axis, -COUNTS, COUNTS, valid) : 0.0f);
        imu.accel_scale[axis] = in_range(FACTORY, 0x28 + 4 * axis, 0.8f, 1.2f, valid) +
                                (user_accel ? in_range(USER, 0x44 + 4 * axis, -0.2f, 0.2f, valid) : 0.0f);
    }
    const float sign = field<uint8_t>(FACTORY, 0x35C) == 0 ? 0.017453292f : -0.017453292f;
    imu.gyro_about_x_rad = sign * in_range(FACTORY, 0x354, -10.0f, 10.0f, valid);
    imu.gyro_about_z_rad = sign * in_range(FACTORY, 0x358, -10.0f, 10.0f, valid);
    imu.valid = valid;
}

}  // namespace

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
    load_imu(out);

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
