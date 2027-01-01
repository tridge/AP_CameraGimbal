// Raw inertial samples to calibrated, filtered body rates and specific force.
#pragma once

#include "kinematics.h"

namespace Gimbal {

struct Imu_Raw {
    int16_t accel[3];  // sensor axes, straight from the part
    int16_t gyro[3];
    int16_t temperature;
};

// Counts are after the axis map, in camera axes.
struct Imu_Calibration {
    Vector3 accel_offset;
    Vector3 accel_scale;
    // Gyro offset per whole degree Celsius from 0. Must outlive the instance. May be null.
    const float (*gyro_offset_table)[3];
    uint8_t gyro_offset_entries;
    Vector3 gyro_offset;     // added to the table entry
    Matrix3 gyro_alignment;  // applied after the offset, see gyro_alignment()
};

// Alignment from two small angles, about Z and then X, as stored by the factory.
Matrix3 gyro_alignment(float about_z_rad, float about_x_rad);

// Second-order Butterworth low pass.
class Low_Pass {
public:
    void configure(float sample_hz, float cutoff_hz);
    void reset();
    float apply(float input);

private:
    float b0_{}, a1_{}, a2_{};
    float x1_{}, x2_{}, y1_{}, y2_{};
};

class Imu_Filter {
public:
    static constexpr float ACCEL_COUNTS_PER_G = 4096.0f;
    static constexpr float GYRO_COUNTS_PER_DEGS = 65.536f;

    bool configure(const Imu_Calibration &calibration, float sample_hz);
    void reset();
    void update(const Imu_Raw &raw);
    void refresh_offset();  // pick the gyro offset for the present temperature

    const Vector3 &accel_g() const { return accel_g_; }
    const Vector3 &gyro_rads() const { return gyro_rads_; }
    float temperature_c() const { return temperature_lp_ / 132.48f + 25.0f; }

private:
    struct Spike_Reject {
        float raw, accepted;
        float apply(float value);
    };

    Imu_Calibration calibration_{};
    float offset_[3]{};
    Spike_Reject spike_[3]{};
    Low_Pass accel_lp_[3]{};
    Low_Pass gyro_lp_[3]{};
    Vector3 accel_g_{};
    Vector3 gyro_rads_{};
    float temperature_lp_{};
    float temperature_gain_{};
};

}  // namespace Gimbal
