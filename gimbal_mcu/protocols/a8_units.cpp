#include "a8_units.h"

#include <math.h>

#include "apcam/target_a8.h"
#include "wire.h"

namespace Gimbal {
namespace Protocol {
namespace {

constexpr float RAD_PER_DEG = 3.14159265358979323846f / 180.0f;

struct Transform {
    float matrix[9];
    float offset_deg[3];
};

#define A8_TRANSFORMS(channel)                                                              \
    {                                                                                       \
        {APCAM_GIMBAL_##channel##_UPRIGHT_MATRIX, APCAM_GIMBAL_##channel##_UPRIGHT_OFFSET}, \
        {APCAM_GIMBAL_##channel##_INVERTED_MATRIX, APCAM_GIMBAL_##channel##_INVERTED_OFFSET} \
    }
// The shared header writes its tables without an f suffix.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-conversion"
constexpr Transform feedback[2] = A8_TRANSFORMS(FEEDBACK);
constexpr Transform private_feedback[2] = A8_TRANSFORMS(PRIVATE_FEEDBACK);
constexpr Transform angle_command[2] = A8_TRANSFORMS(ANGLE_COMMAND);
constexpr Transform rate_command[2] = A8_TRANSFORMS(RATE_COMMAND);
#undef A8_TRANSFORMS

constexpr float pitch_curve[] = APCAM_VENDOR_PITCH_RATE_CURVE;
constexpr float yaw_curve[] = APCAM_VENDOR_YAW_RATE_CURVE;
#pragma GCC diagnostic pop

float wrap_deg(float angle)
{
    return angle > 180.0f ? angle - 360.0f : angle < -180.0f ? angle + 360.0f : angle;
}

// The matrices are orthogonal. The camera maps wire to joint for feedback and joint to
// wire for commands, so the gimbal always needs the transpose.
void inverse(const Transform &transform, const float in[3], float out[3], bool rates)
{
    for (uint8_t row = 0; row < 3; row++) {
        float value = 0.0f;
        for (uint8_t col = 0; col < 3; col++) {
            value += transform.matrix[3 * col + row] * (in[col] - (rates ? 0.0f : transform.offset_deg[col]));
        }
        out[row] = value;
    }
}

// Knots are (command, deg/s) pairs in rising order covering -100..100.
template <size_t N> float interpolate(const float (&curve)[N], float command)
{
    size_t i = 0;
    while (i + 4 < N && command > curve[i + 2]) {
        i += 2;
    }
    return curve[i + 1] + (command - curve[i]) * (curve[i + 3] - curve[i + 1]) / (curve[i + 2] - curve[i]);
}

int16_t tenths(float degrees)
{
    const float scaled = degrees * 10.0f;
    if (!(scaled > -32767.0f && scaled < 32767.0f)) {
        return scaled > 0.0f ? INT16_MAX : scaled < 0.0f ? -INT16_MAX : int16_t{0};
    }
    return static_cast<int16_t>(scaled + (scaled < 0.0f ? -0.5f : 0.5f));
}

bool known(Mounting mounting)
{
    return mounting == Mounting::UPRIGHT || mounting == Mounting::INVERTED;
}

void put_axes(const float degrees[3], uint8_t *out)
{
    put_u16(out, static_cast<uint16_t>(tenths(degrees[YAW_AXIS])));
    put_u16(out + 2, static_cast<uint16_t>(tenths(degrees[PITCH_AXIS])));
    put_u16(out + 4, static_cast<uint16_t>(tenths(degrees[ROLL_AXIS])));
}

void pose(const Transform &transform, const Status &status, float degrees[3])
{
    float joint[3];
    for (uint8_t i = 0; i < 3; i++) {
        joint[i] = status.angle_rad[i] / RAD_PER_DEG;
    }
    inverse(transform, joint, degrees, false);
    for (uint8_t i = 0; i < 3; i++) {
        degrees[i] = wrap_deg(degrees[i]);
    }
}

}  // namespace

bool rates_from_wire(int8_t yaw, int8_t pitch, Mounting mounting, float rate_rads[AXES])
{
    if (yaw < -100 || yaw > 100 || pitch < -100 || pitch > 100) {
        return false;
    }
    const float wire[3] = {0.0f, interpolate(pitch_curve, pitch), interpolate(yaw_curve, yaw)};
    float joint[3];
    inverse(rate_command[mounting == Mounting::INVERTED], wire, joint, true);
    for (uint8_t i = 0; i < 3; i++) {
        rate_rads[i] = joint[i] * RAD_PER_DEG;
    }
    return true;
}

bool angles_from_wire(int16_t yaw, int16_t pitch, Mounting mounting, float angle_rad[AXES])
{
    if (!known(mounting) || yaw < -1800 || yaw > 1800 || pitch < -1800 || pitch > 1800) {
        return false;
    }
    const float wire[3] = {0.0f, pitch / 10.0f, yaw / 10.0f};
    float joint[3];
    inverse(angle_command[mounting == Mounting::INVERTED], wire, joint, false);
    for (uint8_t i = 0; i < 3; i++) {
        angle_rad[i] = wrap_deg(joint[i]) * RAD_PER_DEG;
    }
    return true;
}

bool sdk_pose(const Status &status, uint8_t out[12])
{
    if (!known(status.mounting)) {
        return false;
    }
    const Transform &transform = feedback[status.mounting == Mounting::INVERTED];
    float wire[3];
    pose(transform, status, wire);
    put_axes(wire, out);
    float joint[3];
    for (uint8_t i = 0; i < 3; i++) {
        joint[i] = status.rate_rads[i] / RAD_PER_DEG;
    }
    inverse(transform, joint, wire, true);
    put_axes(wire, out + 6);
    return true;
}

bool private_pose(const Status &status, uint8_t out[6])
{
    if (!known(status.mounting)) {
        return false;
    }
    float wire[3];
    pose(private_feedback[status.mounting == Mounting::INVERTED], status, wire);
    put_axes(wire, out);
    const int16_t yaw = get_i16(out);
    put_u16(out, static_cast<uint16_t>(yaw < 0 ? yaw + 3600 : yaw));
    return true;
}

}  // namespace Protocol
}  // namespace Gimbal
