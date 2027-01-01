// Attitude stabilisation for a three-axis voltage drive, following SIYI A8 Mini stock
// application 0.4.9: same loop rates, gains, limits, signs and state transitions.
//
// The stabiliser turns sensor samples into target angles and a signed q voltage per axis.
// It does not arm, lease, or judge motors: Gimbal::Controller keeps those decisions and
// may lower voltage_limit_v at any time. Not included from stock: FPV mode, image
// tracking, sideways mounting, the custom follow setting and phase-current folding.
//
// Deliberate differences from stock:
//   1. cos(roll joint) is bounded at 0.5 in the axis mix, and a roll joint held there faults.
//   2. Leaving CENTRE needs a converged attitude. Losing the attitude returns to CENTRE.
//   3. Sensor faults (sensor_guard.h) turn the demand off until clear_faults().
//   4. Mounting is detected again after every OFF, not once per power-up.
//   5. Vehicle attitude older than 0.3 s stops aiding at once.
//   6. A heading target easing into its lower yaw limit slows down. Stock uses the wrong sign
//      for the heading margin there, which makes it speed up, by 45 times in one replay.
//   7. A gyro at its rail for 5 ms returns to CENTRE, and the attitude must converge again.
//   8. CENTRE moves a joint that is more than 5 degrees away at 75 deg/s, not at full drive.
//   9. The voltage limit is an input. It falls at once and recovers at 10 V/s.
#pragma once

#include "estimator.h"
#include "imu.h"
#include "sensor_guard.h"
#include "stock_pid.h"
#include "vehicle_aid.h"

namespace Gimbal {

// Values equal the stock control mode numbers.
enum class Stabiliser_State : uint8_t {
    STABILISE = 0,
    LEVEL = 1,   // approach level gently
    CENTRE = 2,  // hold the joints at neutral from the encoders
    OFF = 4,
};

enum class Yaw_Mode : uint8_t { LOCK = 0, FOLLOW = 1 };

enum class Mount : uint8_t { UNKNOWN = 0, UPRIGHT = 1, INVERTED = 2 };

struct Stabiliser_Config {
    uint32_t tick_hz;                     // 1000, 2000, 4000 (stock) or 8000
    uint16_t neutral_count[AXIS_COUNT];   // encoder count at each joint's neutral
    Imu_Calibration imu;
};

struct Stabiliser_Input {
    uint64_t time_us;
    Imu_Raw imu;
    bool imu_valid;
    Encoder_Raw encoder;
    Attitude aircraft;
    bool enable;
    Yaw_Mode yaw_mode;
    float rate_rads[AXIS_COUNT];        // commanded, roll ignored. Zero when expired.
    float voltage_limit_v[AXIS_COUNT];  // from the controller, never raises stock limits
};

struct Stabiliser_Output {
    float q_v[AXIS_COUNT];  // positive lowers every encoder count
    Stabiliser_State state;
    Mount mount;
    Attitude_Status attitude_status;
    Euler attitude;              // relative to the detected mounting
    float joint_rad[AXIS_COUNT];
    float target_rad[AXIS_COUNT];  // roll is always 0, yaw is a joint angle
    uint32_t faults;             // latched sensor_fault_bit() values
    bool aided;
    bool moving;                 // an angle command is still in progress
};

class Stabiliser {
public:
    static constexpr float PITCH_MIN_RAD = -1.5707963f;
    static constexpr float PITCH_MAX_RAD = 0.43633232f;
    static constexpr float YAW_MAX_RAD = 2.3561945f;
    static constexpr float RATE_MAX_RADS = 1.3089969f;

    bool init(const Stabiliser_Config &config);

    // Move to a camera pitch and a yaw joint angle with the stock slew profile.
    // Out of range angles are limited, non-finite ones refused.
    bool command_angle(float pitch_rad, float yaw_rad);
    bool recentre() { return command_angle(0.0f, 0.0f); }

    // The sensors must then pass every check again and the joints are centred first.
    void clear_faults();

    void step(const Stabiliser_Input &input, Stabiliser_Output &output);

    const Stock_Pid &angle_loop(uint8_t axis) const { return angle_[axis]; }
    const Stock_Pid &rate_loop(uint8_t axis) const { return rate_[axis]; }
    const Attitude_Estimator &estimator() const { return estimator_; }
    const Imu_Filter &imu() const { return imu_; }

private:
    void restart();
    void enter(Stabiliser_State state);
    void control(const Stabiliser_Input &input);
    void estimate(const Stabiliser_Input &input);
    uint32_t supervise(const Stabiliser_Input &input);

    void shape_targets(Yaw_Mode mode);
    void slew_angles(Yaw_Mode mode);
    void hold_heading(float joint_yaw_rad);
    void read_attitude();
    void read_joints();
    void update_limits(const Stabiliser_Input &input);

    void angle_loops(Yaw_Mode mode);
    void yaw_reference(Yaw_Mode mode, float &feedback);
    void level_loops(Yaw_Mode mode);
    void centre_loops();
    void rate_loops(float sin_pitch, float cos_pitch);

    void run_stabilise(const Stabiliser_Input &input);
    void run_level(const Stabiliser_Input &input);
    void run_centre(const Stabiliser_Input &input);
    bool overloaded();
    Mount detect_mount() const;
    bool at_stop() const;
    uint32_t ticks_from_ms(uint32_t ms) const { return ms * ticks_per_ms_; }

    Stabiliser_Config config_{};
    Imu_Filter imu_{};
    Attitude_Estimator estimator_{};
    Vehicle_Aid vehicle_{};
    Sensor_Guard guard_{};
    Stock_Pid angle_[AXIS_COUNT]{};
    Stock_Pid rate_[AXIS_COUNT]{};

    Stabiliser_State state_{Stabiliser_State::OFF};
    Mount mount_{Mount::UNKNOWN};
    Joint_Trig trig_{};
    Euler attitude_{};
    Vector3 level_accel_g_{};  // at the last estimator update, for mounting
    uint16_t count_[AXIS_COUNT]{};
    float joint_counts_[AXIS_COUNT]{};  // signed encoder difference from neutral
    float joint_rad_[AXIS_COUNT]{};
    float q_v_[AXIS_COUNT]{};
    float limit_v_[AXIS_COUNT]{};

    float target_pitch_{}, target_yaw_{};
    float goal_pitch_{}, goal_yaw_{};
    float slew_pitch_{}, slew_yaw_{};
    float stick_pitch_{}, stick_yaw_{};
    float sin_target_{}, cos_target_{1.0f};
    float sin_camera_{}, cos_camera_{1.0f};
    float yaw_reference_{}, yaw_feedback_{};
    float heading_{}, heading_offset_{};
    float yaw_rate_{}, previous_yaw_{}, camera_yaw_{};
    float follow_lp_{}, yaw_margin_{};
    float centre_lp_[AXIS_COUNT]{}, centre_aim_[AXIS_COUNT]{};

    uint64_t last_us_{}, last_estimate_us_{};
    uint32_t tick_{}, state_ticks_{}, stall_ticks_{}, stop_ticks_{}, overload_ticks_{};
    uint32_t faults_{};
    uint16_t ticks_per_ms_{}, ticks_per_angle_{}, angle_tick_{};
    Yaw_Mode previous_mode_{Yaw_Mode::FOLLOW};
    bool configured_{}, centre_start_{true}, detect_mount_{true}, angle_active_{}, angle_started_{}, half_rate_{};
    bool aided_{}, previous_aided_{}, overload_{}, roll_guarded_{};
};

}  // namespace Gimbal
