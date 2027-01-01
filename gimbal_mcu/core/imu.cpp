#include "imu.h"

#include <math.h>

#include "units.h"

namespace Gimbal {

Matrix3 gyro_alignment(float about_z_rad, float about_x_rad)
{
    const float sz = sinf(about_z_rad), cz = cosf(about_z_rad);
    const float sx = sinf(about_x_rad), cx = cosf(about_x_rad);
    return {{{cz, sz, 0.0f}, {-sz * cx, cz * cx, sx}, {sz * sx, -cz * sx, cx}}};
}

void Low_Pass::configure(float sample_hz, float cutoff_hz)
{
    const float k = tanf(PI_F * cutoff_hz / sample_hz);
    const float scale = 1.0f / (1.0f + 1.41421356f * k + k * k);
    b0_ = k * k * scale;
    a1_ = 2.0f * (k * k - 1.0f) * scale;
    a2_ = (1.0f - 1.41421356f * k + k * k) * scale;
    reset();
}

void Low_Pass::reset()
{
    x1_ = x2_ = y1_ = y2_ = 0.0f;
}

float Low_Pass::apply(float input)
{
    const float output = b0_ * (input + 2.0f * x1_ + x2_) - a1_ * y1_ - a2_ * y2_;
    x2_ = x1_;
    x1_ = input;
    y2_ = y1_;
    y1_ = output;
    return output;
}

// A jump is believed only when two samples in a row agree on it.
float Imu_Filter::Spike_Reject::apply(float value)
{
    constexpr float JUMP_COUNTS = 2000.0f;
    const bool spike = fabsf(value - accepted) > JUMP_COUNTS && fabsf(value - raw) > JUMP_COUNTS;
    raw = value;
    if (!spike) {
        accepted = value;
    }
    return accepted;
}

bool Imu_Filter::configure(const Imu_Calibration &calibration, float sample_hz)
{
    bool valid = finite(calibration.accel_offset) && finite(calibration.accel_scale) &&
                 finite(calibration.gyro_offset) &&
                 (calibration.gyro_offset_entries == 0) == (calibration.gyro_offset_table == nullptr) &&
                 sample_hz >= 1000.0f && sample_hz <= 8000.0f;
    // A part within its data sheet needs only a few percent of scale and a near-identity alignment.
    const Vector3 &scale = calibration.accel_scale;
    valid = valid && scale.x > 0.8f && scale.x < 1.2f && scale.y > 0.8f && scale.y < 1.2f &&
            scale.z > 0.8f && scale.z < 1.2f;
    for (uint8_t i = 0; i < 3; i++) {
        valid = valid && calibration.gyro_alignment.m[i][i] > 0.9f && calibration.gyro_alignment.m[i][i] < 1.1f;
    }
    if (!valid) {
        return false;
    }
    calibration_ = calibration;
    for (uint8_t i = 0; i < 3; i++) {
        accel_lp_[i].configure(sample_hz, 150.0f);
        gyro_lp_[i].configure(sample_hz, 300.0f);
    }
    temperature_gain_ = 0.001f * 4000.0f / sample_hz;
    reset();
    return true;
}

void Imu_Filter::reset()
{
    for (uint8_t i = 0; i < 3; i++) {
        accel_lp_[i].reset();
        gyro_lp_[i].reset();
        spike_[i] = {};
    }
    accel_g_ = {};
    gyro_rads_ = {};
    temperature_lp_ = 0.0f;
    refresh_offset();
}

void Imu_Filter::refresh_offset()
{
    offset_[0] = calibration_.gyro_offset.x;
    offset_[1] = calibration_.gyro_offset.y;
    offset_[2] = calibration_.gyro_offset.z;
    if (calibration_.gyro_offset_entries == 0) {
        return;
    }
    const float degrees = temperature_c();
    const uint8_t last = static_cast<uint8_t>(calibration_.gyro_offset_entries - 1U);
    uint8_t index = 0;
    if (degrees >= static_cast<float>(last)) {
        index = last;
    } else if (degrees > 0.0f) {
        index = static_cast<uint8_t>(degrees);
    }
    for (uint8_t i = 0; i < 3; i++) {
        offset_[i] += calibration_.gyro_offset_table[index][i];
    }
}

void Imu_Filter::update(const Imu_Raw &raw)
{
    // Sensor axes to camera axes: X = x, Y = -z, Z = y.
    const float accel[3] = {static_cast<float>(raw.accel[0]), -static_cast<float>(raw.accel[2]),
                            static_cast<float>(raw.accel[1])};
    const float gyro[3] = {static_cast<float>(raw.gyro[0]), -static_cast<float>(raw.gyro[2]),
                           static_cast<float>(raw.gyro[1])};
    const Vector3 &offset = calibration_.accel_offset;
    const Vector3 &scale = calibration_.accel_scale;
    constexpr float G_PER_COUNT = 1.0f / ACCEL_COUNTS_PER_G;
    accel_g_.x = accel_lp_[0].apply((accel[0] - offset.x) * scale.x) * G_PER_COUNT;
    accel_g_.y = accel_lp_[1].apply((accel[1] - offset.y) * scale.y) * G_PER_COUNT;
    accel_g_.z = accel_lp_[2].apply((accel[2] - offset.z) * scale.z) * G_PER_COUNT;

    float clean[3];
    for (uint8_t i = 0; i < 3; i++) {
        clean[i] = spike_[i].apply(gyro[i] - offset_[i]);
    }
    float aligned[3];
    for (uint8_t i = 0; i < 3; i++) {
        const float(&row)[3] = calibration_.gyro_alignment.m[i];
        aligned[i] = gyro_lp_[i].apply(row[0] * clean[0] + row[1] * clean[1] + row[2] * clean[2]);
    }
    constexpr float RADS_PER_COUNT = PI_F / 180.0f / GYRO_COUNTS_PER_DEGS;
    gyro_rads_ = {aligned[0] * RADS_PER_COUNT, aligned[1] * RADS_PER_COUNT, aligned[2] * RADS_PER_COUNT};

    temperature_lp_ += temperature_gain_ * (static_cast<float>(raw.temperature) - temperature_lp_);
}

}  // namespace Gimbal
