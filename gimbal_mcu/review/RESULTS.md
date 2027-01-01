# Review results: surviving mutations

Base 5282d4a. Of 893 mutations, 602 were caught, 3 did not compile and 288 survived. I judge 54 of the survivors
equivalent, by reading the code and not by proof. The other 234 are possible test gaps. Some of those may also turn out to
be harmless.

The mutants ran against `test_stabiliser`, `test_pointing` and `test_core`, in optimised builds only. The stock comparison, the
random-plant sweeps, the sanitised builds and the Python closed-loop and protection tests were not run on them, and may catch some.

Gaps that matter most:

- `pointing.cpp:155`: an expired rate is not cleared.
- `pointing.cpp:185`: wrong reported heading when inverted.
- `stabiliser.cpp:580`: overload limits.
- `stabiliser.cpp:601`: attitude lost in STABILISE.
- `monitor.cpp:63-77`: opposed-motor detection.

No defect was found beyond those in the review report. Their reproducers are in this folder: `defects.cpp`, `reversed.cpp` and `longrun.cpp`.
`python3 gimbal_mcu/review/mutate.py SHARD SHARDS` repeats the mutation run.

## Possible test gaps

| Place | Original | Mutation |
|---|---|---|
| controller.cpp:84 | `primary_fault_ = Fault::NONE;` | deleted |
| controller.cpp:85 | `fault_time_us_ = 0;` | deleted |
| controller.cpp:103 | `return false;` | `return true;` |
| controller.cpp:113 | `axis.trajectory.clear();` | deleted |
| controller.cpp:121 | `motion_expiry_us_ = 0;` | deleted |
| controller.cpp:333 | `bool saturated = false;` | `bool saturated = true;` |
| controller.cpp:337 | `return false;` | `return true;` |
| controller.cpp:391 | `const uint32_t time_faults = state_ == State::BOOT \|\| state_ == State::UPDATE_PENDING \|\| !configured_` | `const uint32_t time_faults = state_ == State::BOOT \|\| state_ == State::UPDATE_PENDING && !configured_` |
| controller.cpp:434 | `mode_[i] = Mode::HOLD;` | deleted |
| controller.cpp:440 | `latch(fault_bit(Fault::CONTROL), now_us);` | deleted |
| estimator.cpp:38 | `const float wanted = step - remainder;` | `const float wanted = step + remainder;` |
| estimator.cpp:54 | `sum = lap - ring[0];` | `sum = lap + ring[0];` |
| estimator.cpp:65 | `norm_error_lp_ = 0.03f;` | deleted |
| estimator.cpp:72 | `p = 0.0f;` | deleted |
| estimator.cpp:75 | `noise_ = 35.0f;` | `noise_ = (35.0f * 1.3f);` |
| estimator.cpp:101 | `if (!finite(accel_g) \|\| !finite(gyro_rads) \|\| !finite(measured) \|\| !(dt_s >= 0.0f && dt_s <= 0.01f)) {` | `if (!finite(accel_g) \|\| !finite(gyro_rads) && !finite(measured) \|\| !(dt_s >= 0.0f && dt_s <= 0.01f)) {` |
| estimator.cpp:101 | `if (!finite(accel_g) \|\| !finite(gyro_rads) \|\| !finite(measured) \|\| !(dt_s >= 0.0f && dt_s <= 0.01f)) {` | `if (!finite(accel_g) \|\| !finite(gyro_rads) \|\| !finite(measured) && !(dt_s >= 0.0f && dt_s <= 0.01f)) {` |
| estimator.cpp:101 | `if (!finite(accel_g) \|\| !finite(gyro_rads) \|\| !finite(measured) \|\| !(dt_s >= 0.0f && dt_s <= 0.01f)) {` | `if (!finite(accel_g) \|\| !finite(gyro_rads) \|\| !finite(measured) \|\| !(dt_s >= 0.0f \|\| dt_s <= 0.01f)) {` |
| estimator.cpp:109 | `const float weight = linear_norm_ < 0.2f ? 1.1f - 5.5f * linear_norm_ : 0.0f;` | `const float weight = linear_norm_ < (0.2f * 1.3f) ? 1.1f - 5.5f * linear_norm_ : 0.0f;` |
| estimator.cpp:109 | `const float weight = linear_norm_ < 0.2f ? 1.1f - 5.5f * linear_norm_ : 0.0f;` | `const float weight = linear_norm_ < 0.2f ? 1.1f - (5.5f * 1.3f) * linear_norm_ : 0.0f;` |
| estimator.cpp:113 | `bias_[2].add((measured.x * down.y - measured.y * down.x) * gain, BIAS_LIMIT_RADS);` | deleted |
| estimator.cpp:123 | `normalise(q_, 4);` | deleted |
| estimator.cpp:141 | `(i == j ? 2.0f * dt_s * dt_s : 0.0f);` | `(i == j ? (2.0f * 1.3f) * dt_s * dt_s : 0.0f);` |
| estimator.cpp:153 | `normalise(gravity, 3);` | deleted |
| estimator.cpp:173 | `const float caa = d * f - e * e, cab = c * e - b * f, cac = b * e - c * d;` | `const float caa = d * f - e * e, cab = c * e + b * f, cac = b * e - c * d;` |
| estimator.cpp:174 | `const float scale = 1.0f / (a * caa + b * cab + c * cac);` | `const float scale = 1.0f / (a * caa + b * cab - c * cac);` |
| estimator.cpp:176 | `{cab * scale, (a * f - c * c) * scale, (b * c - a * e) * scale},` | `{cab * scale, (a * f + c * c) * scale, (b * c - a * e) * scale},` |
| estimator.cpp:176 | `{cab * scale, (a * f - c * c) * scale, (b * c - a * e) * scale},` | `{cab * scale, (a * f - c * c) * scale, (b * c + a * e) * scale},` |
| estimator.cpp:177 | `{cac * scale, (b * c - a * e) * scale, (a * d - b * b) * scale}};` | `{cac * scale, (b * c - a * e) * scale, (a * d + b * b) * scale}};` |
| estimator.cpp:197 | `const Vector3 error = {down.x - measured.x, down.y - measured.y, down.z - measured.z};` | `const Vector3 error = {down.x + measured.x, down.y - measured.y, down.z - measured.z};` |
| estimator.cpp:197 | `const Vector3 error = {down.x - measured.x, down.y - measured.y, down.z - measured.z};` | `const Vector3 error = {down.x - measured.x, down.y + measured.y, down.z - measured.z};` |
| estimator.cpp:198 | `const float residual = fminf(norm(error), 0.25f);` | `const float residual = fminf(norm(error), (0.25f * 1.3f));` |
| estimator.cpp:199 | `const float excess = fabsf(norm(measured) - 1.0f);` | `const float excess = fabsf(norm(measured) + 1.0f);` |
| estimator.cpp:201 | `const float blend = static_cast<float>(disagreement_) * 0.001f;` | `const float blend = static_cast<float>(disagreement_) * (0.001f * 1.3f);` |
| estimator.cpp:202 | `const float distance = (1.0f - blend) * residual + blend * excess;` | `const float distance = ((1.0f * 1.3f) - blend) * residual + blend * excess;` |
| estimator.cpp:202 | `const float distance = (1.0f - blend) * residual + blend * excess;` | `const float distance = (1.0f + blend) * residual + blend * excess;` |
| estimator.cpp:203 | `const float root = 1.0f + 20.0f * distance;` | `const float root = 1.0f - 20.0f * distance;` |
| estimator.cpp:211 | `} else if (fabsf(norm_error_lp_) < 0.035f) {` | `} else if (fabsf(norm_error_lp_) < (0.035f * 1.3f)) {` |
| estimator.cpp:211 | `} else if (fabsf(norm_error_lp_) < 0.035f) {` | `} else if (fabsf(norm_error_lp_) >= 0.035f) {` |
| estimator.cpp:212 | `reject_ = false;` | deleted |
| estimator.cpp:213 | `if (residual > 3.0f * excess + 0.05f) {` | `if (residual <= 3.0f * excess + 0.05f) {` |
| estimator.cpp:213 | `if (residual > 3.0f * excess + 0.05f) {` | `if (residual > (3.0f * 1.3f) * excess + 0.05f) {` |
| estimator.cpp:214 | `disagreement_ = disagreement_ < 1000 ? static_cast<uint16_t>(disagreement_ + 1U) : uint16_t{1000};` | `disagreement_ = disagreement_ >= 1000 ? static_cast<uint16_t>(disagreement_ + 1U) : uint16_t{1000};` |
| estimator.cpp:216 | `disagreement_--;` | deleted |
| estimator.cpp:220 | `gyro_norm_lp_ = 0.9f * gyro_norm_lp_ + 0.1f * deg_from_radians(norm(gyro_rads));` | `gyro_norm_lp_ = (0.9f * 1.3f) * gyro_norm_lp_ + 0.1f * deg_from_radians(norm(gyro_rads));` |
| estimator.cpp:220 | `gyro_norm_lp_ = 0.9f * gyro_norm_lp_ + 0.1f * deg_from_radians(norm(gyro_rads));` | `gyro_norm_lp_ = 0.9f * gyro_norm_lp_ - 0.1f * deg_from_radians(norm(gyro_rads));` |
| estimator.cpp:222 | `noise_ = 12.0f - fminf(0.1f * gyro_norm_lp_, 10.0f);` | deleted |
| estimator.cpp:222 | `noise_ = 12.0f - fminf(0.1f * gyro_norm_lp_, 10.0f);` | `noise_ = (12.0f * 1.3f) - fminf(0.1f * gyro_norm_lp_, 10.0f);` |
| estimator.cpp:230 | `boost_left_--;` | deleted |
| estimator.cpp:231 | `noise_ = fmaxf(0.1f * noise_, 1.0f);` | deleted |
| estimator.cpp:231 | `noise_ = fmaxf(0.1f * noise_, 1.0f);` | `noise_ = fmaxf((0.1f * 1.3f) * noise_, 1.0f);` |
| estimator.cpp:231 | `noise_ = fmaxf(0.1f * noise_, 1.0f);` | `noise_ = fmaxf(0.1f * noise_, (1.0f * 1.3f));` |
| estimator.cpp:258 | `const uint32_t elapsed_ms = static_cast<uint32_t>(dt_s * 1000.0f + 0.5f);` | `const uint32_t elapsed_ms = static_cast<uint32_t>(dt_s * 1000.0f + (0.5f * 1.3f));` |
| estimator.cpp:259 | `constexpr float SMOOTH = 0.05f;` | `constexpr float SMOOTH = (0.05f * 1.3f);` |
| estimator.cpp:264 | `const bool near_one_g = fabsf(mean_norm_ - 1.0f) < 0.05f;` | `const bool near_one_g = fabsf(mean_norm_ - 1.0f) < (0.05f * 1.3f);` |
| estimator.cpp:281 | `reacquire();` | deleted |
| kinematics.cpp:37 | `const float sum = fabsf(v.x) + fabsf(v.y) + fabsf(v.z);` | `const float sum = fabsf(v.x) + fabsf(v.y) - fabsf(v.z);` |
| kinematics.cpp:37 | `const float sum = fabsf(v.x) + fabsf(v.y) + fabsf(v.z);` | `const float sum = fabsf(v.x) - fabsf(v.y) + fabsf(v.z);` |
| monitor.cpp:23 | `continuous_ = axis.continuous;` | deleted |
| monitor.cpp:28 | `demand_ = 0.0f;` | deleted |
| monitor.cpp:29 | `opposed_direction_ = 0;` | deleted |
| monitor.cpp:30 | `prove_direction_ = 0;` | deleted |
| monitor.cpp:33 | `mismatch_rad_ = 0.0f;` | deleted |
| monitor.cpp:34 | `stall_since_us_ = now_us;` | deleted |
| monitor.cpp:35 | `tracking_since_us_ = now_us;` | deleted |
| monitor.cpp:38 | `previous_us_ = sample_us;` | deleted |
| monitor.cpp:63 | `opposed_direction_ = 0;` | deleted |
| monitor.cpp:70 | `speed < opposed_speed_rads_ * (1.0f - limits_.opposed_slowing)) {` | `speed < opposed_speed_rads_ * ((1.0f * 1.3f) - limits_.opposed_slowing)) {` |
| monitor.cpp:73 | `opposed_speed_rads_ = speed;` | deleted |
| monitor.cpp:77 | `opposed_speed_rads_ = speed;` | deleted |
| monitor.cpp:86 | `stall_from_rad_ = angle_rad;` | deleted |
| monitor.cpp:116 | `mismatch_since_us_ = sample_us;` | deleted |
| monitor.cpp:117 | `mismatch_rad_ = 0.0f;` | deleted |
| monitor.cpp:131 | `if (direction != prove_direction_) {` | `if (direction == prove_direction_) {` |
| monitor.cpp:133 | `prove_from_rad_ = angle_rad;` | deleted |
| monitor.cpp:143 | `if (has_rate_ && limits_.opposed_demand > 0.0f) {` | `if (has_rate_ \|\| limits_.opposed_demand > 0.0f) {` |
| monitor.cpp:151 | `if (!faults && !proven_) {` | `if (!faults \|\| !proven_) {` |
| pointing.cpp:25 | `if (!axis.present \|\| axis.continuous \|\| axis.drive != Drive_Kind::VOLTAGE) {` | `if (!axis.present && axis.continuous \|\| axis.drive != Drive_Kind::VOLTAGE) {` |
| pointing.cpp:25 | `if (!axis.present \|\| axis.continuous \|\| axis.drive != Drive_Kind::VOLTAGE) {` | `if (!axis.present \|\| axis.continuous && axis.drive != Drive_Kind::VOLTAGE) {` |
| pointing.cpp:41 | `stabiliser_.clear_faults();` | deleted |
| pointing.cpp:47 | `if (command.mode != Mode::ANGLE && command.mode != Mode::RATE) {` | `if (command.mode != Mode::ANGLE && command.mode == Mode::RATE) {` |
| pointing.cpp:74 | `moving_ = command.mode != Mode::HOLD;` | deleted |
| pointing.cpp:92 | `goal.yaw_rad -= PI_F;` | `goal.yaw_rad += PI_F;` |
| pointing.cpp:100 | `stabiliser_.stop();` | deleted |
| pointing.cpp:116 | `constexpr float FILTER_S = 0.01f;` | `constexpr float FILTER_S = (0.01f * 1.3f);` |
| pointing.cpp:117 | `const float dt_s = now_us > last_us_ ? static_cast<float>(static_cast<uint32_t>(now_us - last_us_)) * 1.0e-6f : 0.0f;` | `const float dt_s = now_us > last_us_ ? static_cast<float>(static_cast<uint32_t>(now_us - last_us_)) * (1.0e-6f * 1.3f) : 0.0f;` |
| pointing.cpp:120 | `if (last_us_ && dt_s > 0.0f) {` | `if (last_us_ \|\| dt_s > 0.0f) {` |
| pointing.cpp:137 | `for (uint8_t i = 0; i < AXIS_COUNT; i++) {` | `for (uint8_t i = 0; i >= AXIS_COUNT; i++) {` |
| pointing.cpp:140 | `demand.error_rad[i] = joint_sign(i) * clamp(stabilised_.error_rad[i], GENTLE_RAD);` | deleted |
| pointing.cpp:141 | `demand.setpoint_rad[i] = sample.angle_rad[i] + demand.error_rad[i];` | deleted |
| pointing.cpp:142 | `demand.voltage_v[i] = q_voltage(i, stabilised_.q_v[i]);` | deleted |
| pointing.cpp:152 | `if (moving_ && (!active \|\| now_us >= controller_.motion_expiry_us())) {` | `if (moving_ && (!active && now_us >= controller_.motion_expiry_us())) {` |
| pointing.cpp:153 | `moving_ = false;` | deleted |
| pointing.cpp:155 | `rate = 0.0f;` | deleted |
| pointing.cpp:160 | `input_.yaw_mode = Yaw_Mode::FOLLOW;` | deleted |
| pointing.cpp:172 | `stabilised_.attitude_status == Attitude_Status::COASTING;` | `stabilised_.attitude_status != Attitude_Status::COASTING;` |
| pointing.cpp:173 | `status_.state = stabilised_.state;` | deleted |
| pointing.cpp:177 | `status_.angle_rad[ROLL] = stabilised_.attitude.roll_rad;` | deleted |
| pointing.cpp:177 | `status_.angle_rad[ROLL] = stabilised_.attitude.roll_rad;` | `status_.angle_rad[PITCH] = stabilised_.attitude.roll_rad;` |
| pointing.cpp:181 | `status_.rate_rads[PITCH] = side * joint_rads_[PITCH];` | deleted |
| pointing.cpp:182 | `status_.rate_rads[YAW] = -side * joint_rads_[YAW];` | `status_.rate_rads[YAW] = -side * joint_rads_[PITCH];` |
| pointing.cpp:182 | `status_.rate_rads[YAW] = -side * joint_rads_[YAW];` | `status_.rate_rads[YAW] = side * joint_rads_[YAW];` |
| pointing.cpp:184 | `status_.heading_valid = stabilised_.heading_valid;` | deleted |
| pointing.cpp:185 | `status_.heading_rad = wrap_pi(inverted() ? stabilised_.heading_rad + PI_F : -stabilised_.heading_rad);` | deleted |
| pointing.cpp:185 | `status_.heading_rad = wrap_pi(inverted() ? stabilised_.heading_rad + PI_F : -stabilised_.heading_rad);` | `status_.heading_rad = wrap_pi(inverted() ? stabilised_.heading_rad - PI_F : -stabilised_.heading_rad);` |
| pointing.cpp:211 | `for (uint8_t i = 0; i < AXIS_COUNT; i++) {` | `for (uint8_t i = 0; i >= AXIS_COUNT; i++) {` |
| pointing.cpp:212 | `if ((held_.enabled_axes & axis_bit(i)) && !stabilised_.faults) {` | `if ((held_.enabled_axes & axis_bit(i)) \|\| !stabilised_.faults) {` |
| sensor_guard.cpp:32 | `ticks_per_ms_ = static_cast<uint16_t>(tick_hz / 1000U);` | deleted |
| sensor_guard.cpp:63 | `const bool accel_rail = saturated(word[0]) \|\| saturated(word[1]) \|\| saturated(word[2]);` | `const bool accel_rail = saturated(word[0]) && saturated(word[1]) \|\| saturated(word[2]);` |
| sensor_guard.cpp:108 | `if (m.aided && fabsf(gravity - 1.0f) < 0.05f) {` | `if (m.aided \|\| fabsf(gravity - 1.0f) < 0.05f) {` |
| sensor_guard.cpp:113 | `mismatch = norm(error) > 0.35f;` | `mismatch = norm(error) > (0.35f * 1.3f);` |
| sensor_guard.cpp:121 | `constexpr float DRIVEN_RAD = 0.0523599f;` | `constexpr float DRIVEN_RAD = (0.0523599f * 1.3f);` |
| sensor_guard.cpp:126 | `const bool watched = (m.stabilising \|\| m.centring) && !(m.near_stop_axes & axis_bit(i)) &&` | `const bool watched = (m.stabilising \|\| m.centring) \|\| !(m.near_stop_axes & axis_bit(i)) &&` |
| sensor_guard.cpp:127 | `!(i == YAW && m.yaw_held);` | `!(i != YAW && m.yaw_held);` |
| sensor_guard.cpp:138 | `bool stuck = false;` | `bool stuck = true;` |
| sensor_guard.cpp:147 | `if (fabsf(direction) >= 1.0f) {` | `if (fabsf(direction) >= (1.0f * 1.3f)) {` |
| sensor_guard.cpp:154 | `stuck = f.driven_ms >= CENTRE_STUCK_MS && f.driven_rad > DRIVEN_RAD;` | `stuck = f.driven_ms < CENTRE_STUCK_MS && f.driven_rad > DRIVEN_RAD;` |
| stabiliser.cpp:18 | `constexpr Loop_Gains STABILISE_ANGLE = {55.0f, 1.0e-4f, 0.0f, 100.0f, 45.0f};` | `constexpr Loop_Gains STABILISE_ANGLE = {55.0f, (1.0e-4f * 1.3f), 0.0f, 100.0f, 45.0f};` |
| stabiliser.cpp:20 | `{4.0f, 0.1f, 1.0f, 4.5f, 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}};` | `{(4.0f * 1.3f), 0.1f, 1.0f, 4.5f, 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}};` |
| stabiliser.cpp:20 | `{4.0f, 0.1f, 1.0f, 4.5f, 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}};` | `{4.0f, 0.1f, 1.0f, (4.5f * 1.3f), 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}};` |
| stabiliser.cpp:20 | `{4.0f, 0.1f, 1.0f, 4.5f, 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, 4.5f, 5.0f}};` | `{4.0f, 0.1f, 1.0f, 4.5f, 5.0f}, {2.0f, 0.1f, 2.8f, 4.5f, 5.0f}, {4.0f, 0.1f, 1.0f, (4.5f * 1.3f), 5.0f}};` |
| stabiliser.cpp:21 | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, 1.0f};` | `constexpr Loop_Gains LEVEL_ANGLE = {(10.0f * 1.3f), 0.0f, 0.0f, 50.0f, 1.0f};` |
| stabiliser.cpp:21 | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, 1.0f};` | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, (1.0f * 1.3f)};` |
| stabiliser.cpp:23 | `{1.3f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.5f, 0.05f, 0.5f, 2.0f, 2.0f}};` | `{1.3f, (0.05f * 1.3f), 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.5f, 0.05f, 0.5f, 2.0f, 2.0f}};` |
| stabiliser.cpp:23 | `{1.3f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.5f, 0.05f, 0.5f, 2.0f, 2.0f}};` | `{1.3f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, (0.5f * 1.3f), 2.0f, 2.0f}, {1.5f, 0.05f, 0.5f, 2.0f, 2.0f}};` |
| stabiliser.cpp:23 | `{1.3f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.5f, 0.05f, 0.5f, 2.0f, 2.0f}};` | `{1.3f, 0.05f, 0.5f, 2.0f, 2.0f}, {1.1f, 0.05f, 0.5f, 2.0f, 2.0f}, {(1.5f * 1.3f), 0.05f, 0.5f, 2.0f, 2.0f}};` |
| stabiliser.cpp:25 | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` | `{13.0f, 0.13f, 350.0f, 1.0f, (2.0f * 1.3f)}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` |
| stabiliser.cpp:25 | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, (0.11f * 1.3f), 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` |
| stabiliser.cpp:25 | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, (250.0f * 1.3f), 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` |
| stabiliser.cpp:25 | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, (2.0f * 1.3f)}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` |
| stabiliser.cpp:25 | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, 0.15f, 450.0f, 1.0f, 2.0f}};` | `{13.0f, 0.13f, 350.0f, 1.0f, 2.0f}, {11.0f, 0.11f, 250.0f, 1.0f, 2.0f}, {15.0f, (0.15f * 1.3f), 450.0f, 1.0f, 2.0f}};` |
| stabiliser.cpp:35 | `constexpr float EASE_RAD = 0.08726646f;` | `constexpr float EASE_RAD = (0.08726646f * 1.3f);` |
| stabiliser.cpp:52 | `const float step = fminf(fminf(speed, fmaxf(distance * 8.594367f, 0.03f)) * UNIT_RAD, distance);` | `const float step = fminf(fminf(speed, fmaxf(distance * (8.594367f * 1.3f), 0.03f)) * UNIT_RAD, distance);` |
| stabiliser.cpp:92 | `vehicle_.reset();` | deleted |
| stabiliser.cpp:93 | `guard_.configure(config_.tick_hz);` | deleted |
| stabiliser.cpp:98 | `detect_mount_ = true;` | deleted |
| stabiliser.cpp:99 | `holding_ = pointed_ = heading_goal_ = false;` | deleted |
| stabiliser.cpp:146 | `if (!configured_ \|\| !(fabsf(pitch_rad) < 100.0f) \|\| !(fabsf(yaw_rad) < 100.0f)) {` | `if (!configured_ \|\| !(fabsf(pitch_rad) < (100.0f * 1.3f)) \|\| !(fabsf(yaw_rad) < 100.0f)) {` |
| stabiliser.cpp:151 | `goal_roll_ = target_roll_;` | deleted |
| stabiliser.cpp:152 | `pointed_ = heading_goal_ = false;` | deleted |
| stabiliser.cpp:161 | `constexpr float LARGE_RAD = 0.08726646f;` | `constexpr float LARGE_RAD = (0.08726646f * 1.3f);` |
| stabiliser.cpp:162 | `if (!configured_ \|\| !(fabsf(goal.roll_rad) < 100.0f) \|\| !(fabsf(goal.pitch_rad) < 100.0f) \|\|` | `if (!configured_ && !(fabsf(goal.roll_rad) < 100.0f) \|\| !(fabsf(goal.pitch_rad) < 100.0f) \|\|` |
| stabiliser.cpp:162 | `if (!configured_ \|\| !(fabsf(goal.roll_rad) < 100.0f) \|\| !(fabsf(goal.pitch_rad) < 100.0f) \|\|` | `if (!configured_ \|\| !(fabsf(goal.roll_rad) < 100.0f) && !(fabsf(goal.pitch_rad) < 100.0f) \|\|` |
| stabiliser.cpp:170 | `if (fabsf(pitch - target_pitch_) > LARGE_RAD \|\| fabsf(roll - target_roll_) > LARGE_RAD) {` | `if (fabsf(pitch - target_pitch_) > LARGE_RAD && fabsf(roll - target_roll_) > LARGE_RAD) {` |
| stabiliser.cpp:176 | `if (!heading_goal_) {` | `if (heading_goal_) {` |
| stabiliser.cpp:194 | `slew_roll_ = slew_pitch_ = slew_yaw_ = 0.0f;` | deleted |
| stabiliser.cpp:220 | `if (state_ == Stabiliser_State::STABILISE \|\| state_ == Stabiliser_State::LEVEL) {` | `if (state_ == Stabiliser_State::STABILISE && state_ == Stabiliser_State::LEVEL) {` |
| stabiliser.cpp:221 | `lose_attitude();` | deleted |
| stabiliser.cpp:249 | `output.target_rad[ROLL] = target_roll_;` | `output.target_rad[PITCH] = target_roll_;` |
| stabiliser.cpp:255 | `output.heading_valid = aided_ && vehicle_.heading_ready(config_.heading_settle_ms);` | `output.heading_valid = aided_ \|\| vehicle_.heading_ready(config_.heading_settle_ms);` |
| stabiliser.cpp:259 | `for (uint8_t i = 0; i < AXIS_COUNT; i++) {` | `for (uint8_t i = 0; i >= AXIS_COUNT; i++) {` |
| stabiliser.cpp:260 | `output.error_rad[i] = angle_[i].error();` | deleted |
| stabiliser.cpp:263 | `} else if (state_ == Stabiliser_State::CENTRE) {` | `} else if (state_ != Stabiliser_State::CENTRE) {` |
| stabiliser.cpp:264 | `for (uint8_t i = 0; i < AXIS_COUNT; i++) {` | `for (uint8_t i = 0; i >= AXIS_COUNT; i++) {` |
| stabiliser.cpp:265 | `output.error_rad[i] = angle_[i].error() * (i == ROLL ? -1.0f : 1.0f);` | `output.error_rad[i] = angle_[i].error() * (i == ROLL ? -(1.0f * 1.3f) : 1.0f);` |
| stabiliser.cpp:273 | `if ((tick_ - 1U) % ticks_per_ms_ == 0) {` | `if ((tick_ + 1U) % ticks_per_ms_ == 0) {` |
| stabiliser.cpp:285 | `if (!half_rate_) {` | `if (half_rate_) {` |
| stabiliser.cpp:312 | `if (input.enable && !faults_) {` | `if (input.enable \|\| !faults_) {` |
| stabiliser.cpp:313 | `detect_mount_ = true;` | deleted |
| stabiliser.cpp:352 | `target_roll_ = within(target_roll_ + clamp(input.rate_rads[ROLL], RATE_MAX_RADS) * SHAPE_S,` | `target_roll_ = within(target_roll_ - clamp(input.rate_rads[ROLL], RATE_MAX_RADS) * SHAPE_S,` |
| stabiliser.cpp:380 | `goal_yaw_ = clamp(goal_yaw_, YAW_MAX_RAD);` | deleted |
| stabiliser.cpp:387 | `const float joint = joint_counts_[YAW] * RAD_PER_COUNT;` | `const float joint = joint_counts_[PITCH] * RAD_PER_COUNT;` |
| stabiliser.cpp:430 | `limited_axes_ = static_cast<uint8_t>(limited_axes_ & ~axis_bit(axis));` | deleted |
| stabiliser.cpp:454 | `camera_trig_ = {sinf(attitude_.pitch_rad), cosf(attitude_.pitch_rad), sinf(target_roll_), cosf(target_roll_)};` | deleted |
| stabiliser.cpp:485 | `follow_lp_ = 0.0f;` | deleted |
| stabiliser.cpp:492 | `angle_[YAW].reset();` | deleted |
| stabiliser.cpp:515 | `yaw_margin_ += 0.1f * (error - yaw_margin_);` | `yaw_margin_ += (0.1f * 1.3f) * (error - yaw_margin_);` |
| stabiliser.cpp:533 | `yaw_reference_ = 0.55f * yaw_reference_ + 0.45f * joint_counts_[YAW] * RAD_PER_COUNT;` | deleted |
| stabiliser.cpp:533 | `yaw_reference_ = 0.55f * yaw_reference_ + 0.45f * joint_counts_[YAW] * RAD_PER_COUNT;` | `yaw_reference_ = (0.55f * 1.3f) * yaw_reference_ + 0.45f * joint_counts_[YAW] * RAD_PER_COUNT;` |
| stabiliser.cpp:535 | `if (mode == Yaw_Mode::LOCK) {` | `if (mode != Yaw_Mode::LOCK) {` |
| stabiliser.cpp:536 | `for (uint8_t i = 0; i < 4 && fabsf(target) > 0.5f * PI_F; i++) {` | `for (uint8_t i = 0; i < 4 && fabsf(target) > (0.5f * 1.3f) * PI_F; i++) {` |
| stabiliser.cpp:536 | `for (uint8_t i = 0; i < 4 && fabsf(target) > 0.5f * PI_F; i++) {` | `for (uint8_t i = 0; i < 4 \|\| fabsf(target) > 0.5f * PI_F; i++) {` |
| stabiliser.cpp:537 | `target -= copysignf(PI_F, target);` | `target += copysignf(PI_F, target);` |
| stabiliser.cpp:552 | `centre_aim_[i] = holding_ \|\| fabsf(joint) > REACH_RAD ? joint : 0.0f;` | `centre_aim_[i] = holding_ && fabsf(joint) > REACH_RAD ? joint : 0.0f;` |
| stabiliser.cpp:552 | `centre_aim_[i] = holding_ \|\| fabsf(joint) > REACH_RAD ? joint : 0.0f;` | `centre_aim_[i] = holding_ \|\| fabsf(joint) <= REACH_RAD ? joint : 0.0f;` |
| stabiliser.cpp:579 | `const float roll = fabsf(q_v_[ROLL]), pitch = fabsf(q_v_[PITCH]), yaw = fabsf(q_v_[YAW]);` | `const float roll = fabsf(q_v_[ROLL]), pitch = fabsf(q_v_[PITCH]), yaw = fabsf(q_v_[PITCH]);` |
| stabiliser.cpp:580 | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` | `if (roll > (4.5f * 1.3f) \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` |
| stabiliser.cpp:580 | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` | `if (roll > 4.5f && pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` |
| stabiliser.cpp:580 | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` | `if (roll > 4.5f \|\| pitch > 4.5f && yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` |
| stabiliser.cpp:580 | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > (4.5f * 1.3f) \|\| roll + pitch + yaw > 10.0f) {` |
| stabiliser.cpp:580 | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f && roll + pitch + yaw > 10.0f) {` |
| stabiliser.cpp:580 | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > 10.0f) {` | `if (roll > 4.5f \|\| pitch > 4.5f \|\| yaw > 4.5f \|\| roll + pitch + yaw > (10.0f * 1.3f)) {` |
| stabiliser.cpp:586 | `overload_ticks_ = 0;` | deleted |
| stabiliser.cpp:601 | `lose_attitude();` | deleted |
| stabiliser.cpp:602 | `} else if (overload \|\| fabsf(angle_[PITCH].error()) > 0.1308997f \|\| fabsf(angle_[ROLL].error()) > 0.1308997f \|\|` | `} else if (overload \|\| fabsf(angle_[PITCH].error()) > (0.1308997f * 1.3f) \|\| fabsf(angle_[ROLL].error()) > 0.1308997f \|\|` |
| stabiliser.cpp:602 | `} else if (overload \|\| fabsf(angle_[PITCH].error()) > 0.1308997f \|\| fabsf(angle_[ROLL].error()) > 0.1308997f \|\|` | `} else if (overload \|\| fabsf(angle_[PITCH].error()) > 0.1308997f \|\| fabsf(angle_[PITCH].error()) > 0.1308997f \|\|` |
| stabiliser.cpp:602 | `} else if (overload \|\| fabsf(angle_[PITCH].error()) > 0.1308997f \|\| fabsf(angle_[ROLL].error()) > 0.1308997f \|\|` | `} else if (overload \|\| fabsf(angle_[PITCH].error()) > 0.1308997f \|\| fabsf(angle_[ROLL].error()) > (0.1308997f * 1.3f) \|\|` |
| stabiliser.cpp:605 | `yaw_reference_ = joint_counts_[YAW] * RAD_PER_COUNT;` | `yaw_reference_ = joint_counts_[PITCH] * RAD_PER_COUNT;` |
| stabiliser.cpp:615 | `angle_tick_ = 0;` | deleted |
| stabiliser.cpp:624 | `fabsf(angle_[YAW].error()) < 0.02617994f && state_ticks_ >= ticks_from_ms(250);` | `fabsf(angle_[YAW].error()) < (0.02617994f * 1.3f) && state_ticks_ >= ticks_from_ms(250);` |
| stabiliser.cpp:625 | `stop_ticks_ = at_stop() ? stop_ticks_ + 1U : 0U;` | deleted |
| stabiliser.cpp:630 | `yaw_reference_ = target_yaw_;` | deleted |
| stabiliser.cpp:631 | `heading_offset_ = heading_ - target_yaw_;` | `heading_offset_ = heading_ + target_yaw_;` |
| stabiliser.cpp:632 | `angle_active_ = angle_active_ \|\| pointed_;` | `angle_active_ = angle_active_ && pointed_;` |
| stabiliser.cpp:634 | `enter(Stabiliser_State::CENTRE);` | deleted |
| stabiliser.cpp:645 | `const bool centred = fabsf(joint_counts_[ROLL]) < 50.0f && fabsf(joint_counts_[PITCH]) < 50.0f &&` | `const bool centred = fabsf(joint_counts_[ROLL]) < 50.0f && fabsf(joint_counts_[PITCH]) < (50.0f * 1.3f) &&` |
| stabiliser.cpp:645 | `const bool centred = fabsf(joint_counts_[ROLL]) < 50.0f && fabsf(joint_counts_[PITCH]) < 50.0f &&` | `const bool centred = fabsf(joint_counts_[ROLL]) < 50.0f \|\| fabsf(joint_counts_[PITCH]) < 50.0f &&` |
| stabiliser.cpp:666 | `estimator_.boost();` | deleted |
| stabiliser.cpp:669 | `target_trig_ = {0.0f, 1.0f, 0.0f, 1.0f};` | deleted |
| stabiliser.cpp:669 | `target_trig_ = {0.0f, 1.0f, 0.0f, 1.0f};` | `target_trig_ = {0.0f, (1.0f * 1.3f), 0.0f, 1.0f};` |
| stabiliser.cpp:670 | `target_yaw_ = yaw_reference_ = joint_counts_[YAW] * RAD_PER_COUNT;` | deleted |
| stabiliser.cpp:690 | `return fabsf(joint_counts_[ROLL]) >= 290.0f \|\| joint_counts_[PITCH] >= 495.0f \|\|` | `return fabsf(joint_counts_[ROLL]) >= 290.0f \|\| joint_counts_[PITCH] >= (495.0f * 1.3f) \|\|` |
| stabiliser.cpp:691 | `joint_counts_[PITCH] <= -1490.0f \|\| fabsf(joint_counts_[YAW]) >= 1890.0f;` | `joint_counts_[PITCH] <= -(1490.0f * 1.3f) \|\| fabsf(joint_counts_[YAW]) >= 1890.0f;` |
| stabiliser.cpp:691 | `joint_counts_[PITCH] <= -1490.0f \|\| fabsf(joint_counts_[YAW]) >= 1890.0f;` | `joint_counts_[PITCH] <= -1490.0f \|\| fabsf(joint_counts_[PITCH]) >= 1890.0f;` |
| stabiliser.cpp:691 | `joint_counts_[PITCH] <= -1490.0f \|\| fabsf(joint_counts_[YAW]) >= 1890.0f;` | `joint_counts_[PITCH] <= -1490.0f \|\| fabsf(joint_counts_[YAW]) >= (1890.0f * 1.3f);` |
| stabiliser.cpp:703 | `goal_yaw_ = target_yaw_;` | deleted |
| stabiliser.cpp:723 | `constexpr float NEAR = 20.0f;` | `constexpr float NEAR = (20.0f * 1.3f);` |
| stabiliser.cpp:724 | `if (fabsf(joint_counts_[ROLL]) >= 290.0f - NEAR) {` | `if (fabsf(joint_counts_[PITCH]) >= 290.0f - NEAR) {` |
| stabiliser.cpp:727 | `if (joint_counts_[PITCH] >= 495.0f - NEAR \|\| joint_counts_[PITCH] <= -1490.0f + NEAR) {` | `if (joint_counts_[PITCH] >= (495.0f * 1.3f) - NEAR \|\| joint_counts_[PITCH] <= -1490.0f + NEAR) {` |
| stabiliser.cpp:727 | `if (joint_counts_[PITCH] >= 495.0f - NEAR \|\| joint_counts_[PITCH] <= -1490.0f + NEAR) {` | `if (joint_counts_[PITCH] >= 495.0f + NEAR \|\| joint_counts_[PITCH] <= -1490.0f + NEAR) {` |
| stabiliser.cpp:727 | `if (joint_counts_[PITCH] >= 495.0f - NEAR \|\| joint_counts_[PITCH] <= -1490.0f + NEAR) {` | `if (joint_counts_[PITCH] >= 495.0f - NEAR && joint_counts_[PITCH] <= -1490.0f + NEAR) {` |
| stabiliser.cpp:730 | `if (fabsf(joint_counts_[YAW]) >= 1890.0f - NEAR) {` | `if (fabsf(joint_counts_[PITCH]) >= 1890.0f - NEAR) {` |
| stabiliser.cpp:730 | `if (fabsf(joint_counts_[YAW]) >= 1890.0f - NEAR) {` | `if (fabsf(joint_counts_[YAW]) >= (1890.0f * 1.3f) - NEAR) {` |
| stock_pid.h:36 | `const float output_limit = external_limit < gains_.output_limit ? external_limit : gains_.output_limit;` | `const float output_limit = external_limit >= gains_.output_limit ? external_limit : gains_.output_limit;` |
| trajectory.cpp:30 | `const int32_t nearest = static_cast<int32_t>(turns + (turns < 0.0f ? -0.5f : 0.5f));` | `const int32_t nearest = static_cast<int32_t>(turns + (turns < 0.0f ? -0.5f : (0.5f * 1.3f)));` |
| trajectory.cpp:46 | `motion_ = Motion::HOLD;` | deleted |
| trajectory.cpp:94 | `stopping_rate(max_rad_ - setpoint_rad_, accel_max_radss_, dt_s));` | `stopping_rate(max_rad_ + setpoint_rad_, accel_max_radss_, dt_s));` |
| trajectory.cpp:102 | `} else if (setpoint_rad_ < min_rad_ \|\| setpoint_rad_ > max_rad_) {` | `} else if (setpoint_rad_ < min_rad_ && setpoint_rad_ > max_rad_) {` |
| trajectory.cpp:103 | `setpoint_rad_ = clamp(setpoint_rad_, min_rad_, max_rad_);` | deleted |
| trajectory.cpp:104 | `setpoint_rads_ = 0.0f;` | deleted |
| vehicle_aid.cpp:11 | `if (!aircraft.valid \|\| aircraft.time_us > now_us \|\| now_us - aircraft.time_us > MAX_AGE_US \|\|` | `if (!aircraft.valid \|\| aircraft.time_us > now_us && now_us - aircraft.time_us > MAX_AGE_US \|\|` |
| vehicle_aid.cpp:16 | `const float length = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];` | `const float length = q[0] * q[0] + q[1] * q[1] - q[2] * q[2] + q[3] * q[3];` |
| vehicle_aid.cpp:17 | `if (!(length > 0.98f && length < 1.02f)) {` | `if (!(length > 0.98f && length < (1.02f * 1.3f))) {` |
| vehicle_aid.cpp:47 | `const float n[3][3] = {{1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - w * z), 2.0f * (x * z + w * y)},` | `const float n[3][3] = {{1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - w * z), (2.0f * 1.3f) * (x * z + w * y)},` |
| vehicle_aid.cpp:48 | `{2.0f * (x * y + w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - w * x)},` | `{2.0f * (x * y + w * z), 1.0f - 2.0f * (x * x + z * z), (2.0f * 1.3f) * (y * z - w * x)},` |
| vehicle_aid.cpp:49 | `{2.0f * (x * z - w * y), 2.0f * (y * z + w * x), 1.0f - 2.0f * (x * x + y * y)}};` | `{2.0f * (x * z - w * y), 2.0f * (y * z + w * x), 1.0f - (2.0f * 1.3f) * (x * x + y * y)}};` |
| vehicle_aid.cpp:68 | `constexpr float LIMIT_RADS = 0.06108652f;` | `constexpr float LIMIT_RADS = (0.06108652f * 1.3f);` |
| vehicle_aid.cpp:77 | `resync_ = false;` | `resync_ = true;` |
| vehicle_aid.cpp:86 | `correction_ = clamp(correction_, 0.3f * LIMIT_RADS);` | deleted |
| vehicle_aid.cpp:86 | `correction_ = clamp(correction_, 0.3f * LIMIT_RADS);` | `correction_ = clamp(correction_, (0.3f * 1.3f) * LIMIT_RADS);` |
| vehicle_aid.cpp:87 | `integral_ = clamp(integral_, 0.3f * LIMIT_RADS);` | `integral_ = clamp(integral_, (0.3f * 1.3f) * LIMIT_RADS);` |
| vehicle_aid.cpp:89 | `gain = 0.05f;` | deleted |
| vehicle_aid.cpp:93 | `integral_ = clamp(integral_ + 0.01f * error * dt_s, LIMIT_RADS);` | `integral_ = clamp(integral_ + (0.01f * 1.3f) * error * dt_s, LIMIT_RADS);` |
| vehicle_aid.cpp:94 | `correction_ = clamp(integral_ + 0.1f * error, LIMIT_RADS);` | `correction_ = clamp(integral_ + (0.1f * 1.3f) * error, LIMIT_RADS);` |

## Judged equivalent

| Place | Original | Mutation | Why |
|---|---|---|---|
| controller.cpp:217 | `axis_[axis].trajectory.seed(sample.angle_rad[axis], has_rate ? sample.rate_rads[axis] : 0.0f);` | `axis_[axis].trajectory.seed(sample.angle_rad[axis], has_rate ? sample.rate_rads[axis] : (0.0f * 1.3f));` | zero times 1.3 is zero |
| controller.cpp:433 | `axis_[i].trajectory.seed(sample.angle_rad[i], 0.0f);` | `axis_[i].trajectory.seed(sample.angle_rad[i], (0.0f * 1.3f));` | zero times 1.3 is zero |
| estimator.cpp:141 | `(i == j ? 2.0f * dt_s * dt_s : 0.0f);` | `(i == j ? 2.0f * dt_s * dt_s : (0.0f * 1.3f));` | zero times 1.3 is zero |
| estimator.cpp:162 | `if (!(fabsf(q_[0]) <= 1.01f) \|\| !(covariance_[0] >= 0.0f && covariance_[0] < 100.0f)) {` | `if (!(fabsf(q_[0]) <= 1.01f) \|\| !(covariance_[0] >= (0.0f * 1.3f) && covariance_[0] < 100.0f)) {` | zero times 1.3 is zero |
| estimator.cpp:271 | `agree_ms_ = contradict_ms_ = 0;` | deleted | reacquire() clears both before they are used again |
| estimator.cpp:272 | `coast_ms_ = 0;` | deleted | already zero: reacquire() clears it and only valid states count it |
| kinematics.cpp:15 | `return value == value ? value : 0.0f;` | `return value == value ? value : (0.0f * 1.3f);` | zero times 1.3 is zero |
| kinematics.cpp:38 | `return sum < 1.0e30f;` | `return sum < (1.0e30f * 1.3f);` | differs only for inputs near 1e30 |
| monitor.cpp:28 | `demand_ = 0.0f;` | `demand_ = (0.0f * 1.3f);` | zero times 1.3 is zero |
| monitor.cpp:33 | `mismatch_rad_ = 0.0f;` | `mismatch_rad_ = (0.0f * 1.3f);` | zero times 1.3 is zero |
| monitor.cpp:39 | `proven_ = limits_.startup_demand == 0.0f;` | `proven_ = limits_.startup_demand == (0.0f * 1.3f);` | zero times 1.3 is zero |
| monitor.cpp:50 | `: demand.kind == Drive_Kind::VOLTAGE ? demand.voltage_v : 0.0f;` | `: demand.kind == Drive_Kind::VOLTAGE ? demand.voltage_v : (0.0f * 1.3f);` | zero times 1.3 is zero |
| monitor.cpp:66 | `const int8_t direction = demand_ > 0.0f ? 1 : -1;` | `const int8_t direction = demand_ > (0.0f * 1.3f) ? 1 : -1;` | zero times 1.3 is zero |
| monitor.cpp:69 | `if (direction != opposed_direction_ \|\| along > 0.0f \|\|` | `if (direction != opposed_direction_ \|\| along > (0.0f * 1.3f) \|\|` | zero times 1.3 is zero |
| monitor.cpp:109 | `mismatch_rad_ += rate_rads * dt_s - change(angle_rad, previous_rad_);` | `mismatch_rad_ -= rate_rads * dt_s - change(angle_rad, previous_rad_);` | the sum is negated and only its magnitude is used |
| monitor.cpp:130 | `const int8_t direction = !driven ? int8_t{0} : demand_ > 0.0f ? int8_t{1} : int8_t{-1};` | `const int8_t direction = !driven ? int8_t{0} : demand_ > (0.0f * 1.3f) ? int8_t{1} : int8_t{-1};` | zero times 1.3 is zero |
| pointing.cpp:35 | `input_.yaw_mode = Yaw_Mode::FOLLOW;` | deleted | supervise() sets FOLLOW every millisecond while not active |
| pointing.cpp:77 | `rate = 0.0f;` | `rate = (0.0f * 1.3f);` | zero times 1.3 is zero |
| pointing.cpp:103 | `input_.rate_rads[i] = (command.axes & axis_bit(i)) ? joint_sign(i) * command.rate_rads[i] : 0.0f;` | `input_.rate_rads[i] = (command.axes & axis_bit(i)) ? joint_sign(i) * command.rate_rads[i] : (0.0f * 1.3f);` | zero times 1.3 is zero |
| pointing.cpp:117 | `const float dt_s = now_us > last_us_ ? static_cast<float>(static_cast<uint32_t>(now_us - last_us_)) * 1.0e-6f : 0.0f;` | `const float dt_s = now_us > last_us_ ? static_cast<float>(static_cast<uint32_t>(now_us - last_us_)) * 1.0e-6f : (0.0f * 1.3f);` | zero times 1.3 is zero |
| pointing.cpp:120 | `if (last_us_ && dt_s > 0.0f) {` | `if (last_us_ && dt_s > (0.0f * 1.3f)) {` | zero times 1.3 is zero |
| pointing.cpp:135 | `sample.aircraft = input_.aircraft;` | deleted | the controller never reads sample.aircraft |
| pointing.cpp:155 | `rate = 0.0f;` | `rate = (0.0f * 1.3f);` | zero times 1.3 is zero |
| pointing.cpp:164 | `input_.voltage_limit_v[i] = active ? controller_.demand_limit(i) : 0.0f;` | `input_.voltage_limit_v[i] = active ? controller_.demand_limit(i) : (0.0f * 1.3f);` | zero times 1.3 is zero |
| sensor_guard.cpp:37 | `configure(ticks_per_ms_ * 1000U);` | deleted | Sensor_Guard::reset() has no caller |
| sensor_guard.cpp:131 | `f = {m.count[i], 0, 0, m.camera_rad[i], m.camera_rad[i], 0.0f};` | `f = {m.count[i], 0, 0, m.camera_rad[i], m.camera_rad[i], (0.0f * 1.3f)};` | zero times 1.3 is zero |
| sensor_guard.cpp:152 | `f.driven_rad = 0.0f;` | `f.driven_rad = (0.0f * 1.3f);` | zero times 1.3 is zero |
| stabiliser.cpp:12 | `constexpr float ANGLE_HZ = 500.0f;` | `constexpr float ANGLE_HZ = (500.0f * 1.3f);` | used only as both arguments of a ratio |
| stabiliser.cpp:18 | `constexpr Loop_Gains STABILISE_ANGLE = {55.0f, 1.0e-4f, 0.0f, 100.0f, 45.0f};` | `constexpr Loop_Gains STABILISE_ANGLE = {55.0f, 1.0e-4f, (0.0f * 1.3f), 100.0f, 45.0f};` | zero times 1.3 is zero |
| stabiliser.cpp:21 | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, 1.0f};` | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, (0.0f * 1.3f), 0.0f, 50.0f, 1.0f};` | zero times 1.3 is zero |
| stabiliser.cpp:21 | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, 1.0f};` | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, (0.0f * 1.3f), 50.0f, 1.0f};` | zero times 1.3 is zero |
| stabiliser.cpp:21 | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, 50.0f, 1.0f};` | `constexpr Loop_Gains LEVEL_ANGLE = {10.0f, 0.0f, 0.0f, (50.0f * 1.3f), 1.0f};` | LEVEL has ki = 0, so its integral limit never acts |
| stabiliser.cpp:130 | `rate_[i].reset();` | deleted | CENTRE does not use the rate loops, and leaving it configures them again |
| stabiliser.cpp:133 | `angle_[i].reset();` | deleted | OFF does not use the angle loops, and leaving it configures them again |
| stabiliser.cpp:141 | `angle_tick_ = static_cast<uint16_t>(ticks_per_angle_ - 1U);` | `angle_tick_ = static_cast<uint16_t>(ticks_per_angle_ + 1U);` | either value runs the slow loop in the next tick |
| stabiliser.cpp:194 | `slew_roll_ = slew_pitch_ = slew_yaw_ = 0.0f;` | `slew_roll_ = slew_pitch_ = slew_yaw_ = (0.0f * 1.3f);` | zero times 1.3 is zero |
| stabiliser.cpp:238 | `q = 0.0f;` | `q = (0.0f * 1.3f);` | zero times 1.3 is zero |
| stabiliser.cpp:390 | `const float other = wanted > 0.0f ? wanted - TURN : wanted + TURN;` | `const float other = wanted > (0.0f * 1.3f) ? wanted - TURN : wanted + TURN;` | zero times 1.3 is zero |
| stabiliser.cpp:449 | `attitude_.pitch_rad += attitude_.pitch_rad <= 0.0f ? PI_F : -PI_F;` | `attitude_.pitch_rad += attitude_.pitch_rad <= (0.0f * 1.3f) ? PI_F : -PI_F;` | zero times 1.3 is zero |
| stabiliser.cpp:478 | `const float gain = mode == Yaw_Mode::FOLLOW ? FOLLOW_GAIN : 0.0f;` | `const float gain = mode == Yaw_Mode::FOLLOW ? FOLLOW_GAIN : (0.0f * 1.3f);` | zero times 1.3 is zero |
| stabiliser.cpp:485 | `follow_lp_ = 0.0f;` | `follow_lp_ = (0.0f * 1.3f);` | zero times 1.3 is zero |
| stabiliser.cpp:698 | `const float dt_s = first \|\| elapsed_us > 10000U ? 0.0f : static_cast<float>(elapsed_us) * 1.0e-6f;` | `const float dt_s = first \|\| elapsed_us > 10000U ? (0.0f * 1.3f) : static_cast<float>(elapsed_us) * 1.0e-6f;` | zero times 1.3 is zero |
| stock_pid.h:29 | `void reset() { error_ = integral_ = output_ = 0.0f; }` | `void reset() { error_ = integral_ = output_ = (0.0f * 1.3f); }` | zero times 1.3 is zero |
| stock_pid.h:32 | `float step(float setpoint, float feedback, float external_limit = 1.0e9f)` | `float step(float setpoint, float feedback, float external_limit = (1.0e9f * 1.3f))` | the default is above every gain limit either way |
| trajectory.cpp:17 | `if (distance_rad <= 0.0f) {` | `if (distance_rad <= (0.0f * 1.3f)) {` | zero times 1.3 is zero |
| trajectory.cpp:18 | `return 0.0f;` | `return (0.0f * 1.3f);` | zero times 1.3 is zero |
| trajectory.cpp:30 | `const int32_t nearest = static_cast<int32_t>(turns + (turns < 0.0f ? -0.5f : 0.5f));` | `const int32_t nearest = static_cast<int32_t>(turns + (turns < (0.0f * 1.3f) ? -0.5f : 0.5f));` | zero times 1.3 is zero |
| trajectory.cpp:41 | `clear();` | deleted | the controller configures only a new, zeroed object |
| trajectory.cpp:47 | `target_ = 0.0f;` | deleted | HOLD ignores target_, and every move sets it |
| trajectory.cpp:47 | `target_ = 0.0f;` | `target_ = (0.0f * 1.3f);` | zero times 1.3 is zero |
| trajectory.cpp:48 | `setpoint_rad_ = 0.0f;` | `setpoint_rad_ = (0.0f * 1.3f);` | zero times 1.3 is zero |
| trajectory.cpp:89 | `rate = distance < 0.0f ? -stopping_rate(-distance, accel_max_radss_, dt_s)` | `rate = distance < (0.0f * 1.3f) ? -stopping_rate(-distance, accel_max_radss_, dt_s)` | zero times 1.3 is zero |
| vehicle_aid.cpp:70 | `const float yaw_rads = dt_s > 0.0f ? wrap_pi(camera_yaw_rad - previous_camera_yaw_) / dt_s : 0.0f;` | `const float yaw_rads = dt_s > (0.0f * 1.3f) ? wrap_pi(camera_yaw_rad - previous_camera_yaw_) / dt_s : 0.0f;` | zero times 1.3 is zero |
| vehicle_aid.cpp:70 | `const float yaw_rads = dt_s > 0.0f ? wrap_pi(camera_yaw_rad - previous_camera_yaw_) / dt_s : 0.0f;` | `const float yaw_rads = dt_s > 0.0f ? wrap_pi(camera_yaw_rad - previous_camera_yaw_) / dt_s : (0.0f * 1.3f);` | zero times 1.3 is zero |

