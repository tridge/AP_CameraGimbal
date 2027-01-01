// C entry points so that whole_path.py can close the loop around the emulated image with the
// synthetic plant. Its motor, inertia and friction are invented, see sim/gimbal_plant.h.
#include <cmath>
#include <cstring>

#include "../../../drivers/commutation.h"
#include "../../../sim/gimbal_plant.h"

extern "C" {

Sim::Gimbal_Plant *plant_new(unsigned seed)
{
    Sim::Plant_Config config;
    config.seed = seed;
    config.demand_delay_ticks = 0;  // the image itself adds the real delays
    config.imu_delay_ticks = 0;
    auto *plant = new Sim::Gimbal_Plant(config);
    plant->set_base({});
    return plant;
}

// Angles are roll, pitch, yaw in radians. Encoders come in the board's order.
void plant_step(Sim::Gimbal_Plant *plant, const float q_v[3], const double base_rad[3], int16_t imu[6],
                uint16_t encoder[3], double camera_rad[3])
{
    Sim::Base_Motion base{};
    for (int i = 0; i < 3; i++) base.angle_rad[i] = base_rad[i];
    plant->step(q_v, base);
    const Gimbal::Imu_Raw raw = plant->imu();
    std::memcpy(imu, raw.accel, 6);
    std::memcpy(imu + 3, raw.gyro, 6);
    const Gimbal::Encoder_Raw e = plant->encoder();
    const int board[3] = {Gimbal::YAW, Gimbal::ROLL, Gimbal::PITCH};
    for (int i = 0; i < 3; i++) encoder[i] = e.count[board[i]];
    const Gimbal::Euler camera = plant->camera();
    camera_rad[0] = camera.roll_rad, camera_rad[1] = camera.pitch_rad, camera_rad[2] = camera.yaw_rad;
}

// The voltage along the torque axis that three phase compares give at this count. motor-equal
// proves commutate() against stock.
float plant_q(uint16_t count, uint16_t a, uint16_t b, uint16_t c)
{
    const auto vector = [](double x, double y, double z, double out[2]) {
        out[0] = x - (y + z) / 2, out[1] = (y - z) * std::sqrt(3.0) / 2;
    };
    const Gimbal::Phase_Compares one = Gimbal::commutate(count, 1.0f);
    double v[2], unit[2];
    vector(a, b, c, v);
    vector(one.a, one.b, one.c, unit);
    return static_cast<float>((v[0] * unit[0] + v[1] * unit[1]) / (unit[0] * unit[0] + unit[1] * unit[1]));
}

}  // extern "C"
