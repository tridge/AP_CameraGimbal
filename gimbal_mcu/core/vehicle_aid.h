// Vehicle attitude as a gravity and heading reference for the camera.
#pragma once

#include "kinematics.h"

namespace Gimbal {

class Vehicle_Aid {
public:
    // Stock counts messages in whole seconds and needs more than 15. The age limit is an
    // addition: stock keeps using the last attitude for up to two seconds after loss.
    static constexpr uint16_t MIN_MESSAGES = 16;
    static constexpr uint32_t MAX_AGE_US = 300000;
    static constexpr uint32_t CURRENT_US = 80000;

    void reset() { *this = Vehicle_Aid{}; }

    // Each tick. A record counts once, when its time advances. Stale, future and
    // non-unit records are ignored.
    void receive(uint64_t now_us, const Attitude &aircraft);
    void end_second();  // each 1 s boundary

    bool fresh(uint64_t now_us) const;
    // The joints move on while the last message stays. Together they no longer give an attitude.
    bool current(uint64_t now_us) const { return now_us >= last_us_ && now_us - last_us_ <= CURRENT_US; }

    // Camera attitude implied by the vehicle and joint angles. Inverted means that the
    // gimbal hangs upside down relative to normal mounting on the vehicle.
    void project(const Joint_Trig &joints, bool inverted);
    const Vector3 &gravity() const { return gravity_; }

    // Heading filter at 1 kHz: gyro yaw with a slow limited correction to the vehicle.
    void update_yaw(bool aided, bool current, float camera_yaw_rad, float dt_s);
    bool heading_ready(uint32_t ms) const { return settle_ >= ms; }  // the yaw filter has caught up
    void resync() { resync_ = true; }
    float yaw_rad() const { return yaw_out_; }  // within +-pi

private:
    uint64_t last_us_{};
    float q_[4]{1.0f, 0.0f, 0.0f, 0.0f};
    Vector3 gravity_{0.0f, 0.0f, 1.0f};
    float vehicle_yaw_{}, previous_camera_yaw_{};
    float yaw_{}, yaw_out_{}, correction_{}, integral_{};
    uint16_t messages_{}, settle_{};
    bool enough_{}, resync_{}, has_message_{};
};

}  // namespace Gimbal
