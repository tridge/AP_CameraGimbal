# Camera attitude with automatic aiding

[Encoder_Attitude](../gimbal_mcu/core/encoder_attitude.h) estimates camera orientation
and gyro bias. Pieter van Goor developed the gyro and vehicle/encoder rotation
observer in `gimbal_attitude.py`. The C++ implementation adds automatic fallback
to gravity, velocity compensation, and optional prediction to the joint epoch.

The class runs independently of the current motor controller. Log the two estimates
side by side before using this one for feedback. Keep the firmware's calibration,
sensor health, mounting and external source checks.

## Mode selection

Call `integrate` on every tick, then pass new measurements. Check `valid()` before
reading the outputs. `mode()` reports which corrections are available.

| Mode | Required inputs | What it does |
| --- | --- | --- |
| `STANDALONE` | Camera gyro and accelerometer | Uses gravity to estimate tilt and observable gyro bias. Yaw starts at zero or continues from the last fix and can drift. |
| `ATTITUDE_AIDED` | Gyro, vehicle attitude, calibrated joints and known mount | Uses Pieter's full rotation observer. A fresh attitude takes precedence over raw accelerometer tilt. |
| `NAVIGATION_AIDED` | Attitude aiding plus specific force and timestamped NED velocity | Removes mean translational acceleration over each velocity interval and adds a tilt correction. |

Position coordinates are unnecessary. A position message may carry the velocity,
but position by itself cannot enable navigation aiding. The velocity interval must
be 10–300 ms. A first fix primes the difference. Navigation starts on the tick
after a usable pair. Missing IMU history, a velocity discontinuity over 2 g or an
inconsistent gravity residual prevents navigation correction. An original fix
repeated with its original timestamp cannot extend freshness.

Each external source expires independently after 300 ms. Losing velocity leaves
attitude aiding. Losing attitude selects standalone even if velocity continues.
When gravity is unavailable, gyro propagation alone is allowed for up to 300 ms
since the last usable tilt reference. Gyro-only callers may omit the third
`integrate` argument. They need vehicle attitude to initialise and remain valid.

At startup the first plausible gravity vector sets tilt. An attitude on that same
tick takes priority. Once running, switching preserves orientation and bias.
The observer slews toward a returning absolute heading, including a half-turn
difference. Mode selection can precede convergence. A new seed after **loss of
validity** can step. Bad gyro data, repeated or reversed ticks, gaps over 100 ms
or angular increments over 0.5 rad reset the filter. Use stricter board deadlines.
Call `reset()` on mount, calibration, clock epoch or heading reference changes.

Standalone accepts 0.9–1.1 g, which rejects gross disturbances. A sustained
horizontal acceleration of 0.25 g still looks like a 14° tilt. Start at rest
when possible. This mode cannot distinguish all acceleration from gravity.

## Using the class

Use one instance per camera. Times are local monotonic microseconds. Map aircraft
timestamps into this clock and account for any known residual estimation lag.
Supply **current** calibrated joints. An optional final argument to either
attitude update is a pointer to time-matched vehicle body rates in FRD rad/s.
This applies a constant-rate rotation before the mount and joints, limited to
150 ms of prediction and one radian. Leave it null for already aligned attitude
or when rates are unreliable. Reject badly delayed inputs upstream. See the
[delay experiments and relay limitations](encoder-attitude-delay.md).

For the A8, a candidate logging point is the 1 kHz phase immediately after
`read_joints()` in `Stabiliser::control`. Check the [execution budget](encoder-attitude-delay.md#a8-execution-budget)
after linking. The example assumes the samples are aligned. The current
board path supplies a receipt timestamp and has no independent velocity record.

```cpp
const auto &w = imu_.gyro_rads();
const auto &a = imu_.accel_g();
const auto &fc = input.aircraft;
if (observer_.integrate(input.time_us, {w.x, w.y, w.z}, {a.x, a.y, a.z}) &&
    fc.valid && mount_ != Mount::UNKNOWN &&
    vehicle_.fresh(input.time_us) && vehicle_.current(input.time_us)) {
    observer_.update_a8(fc.time_us, fc.quaternion_wxyz, joint_rad_, mount_ == Mount::INVERTED);
}
```

If a healthy, independently timestamped velocity is available, call
`observer_.update_velocity_ned(fix_us, {vn, ve, vd})` in the same execution
context after a successful tick. Use metres per second. A true return means the
sample was stored. Use `mode()` on the following tick to see if it provided aid.

For the MT11 C reconstruction, a C++ wrapper for one camera follows. Declare
the functions in a shared header with C linkage for C++. Call reset on boot.
In `controller_irq` after `mt_select`, pass the gyro and acceleration arrays
from `imu`, the chosen vehicle pitch/roll/heading array `pry`, the x/y/z components
of `mt11_joints`, `s->mount` and `s->external`. Pass a null `ned` when the velocity
timestamp or fix is unreliable. Keep the original timestamp for a cached packet.
Use a hardware clock or convert the total tick count. Rounding each 312.5 µs
interval to 312 µs causes drift.

```cpp
static Gimbal::Encoder_Attitude observer;

extern "C" void mt11_observer_reset()
{
    observer.reset();
}

extern "C" bool mt11_observer_tick(uint64_t now_us, const float *w, const float *acc,
                                   uint64_t attitude_us, const float *pry, float x, float y,
                                   float z, unsigned mount, bool external,
                                   uint64_t velocity_us, const float *ned)
{
    if (!observer.integrate(now_us, {w[0], w[1], w[2]}, {acc[0], acc[1], acc[2]})) {
        return false;
    }
    if (external) {
        observer.update_mt11(attitude_us, pry, {x, y, z}, mount);
    }
    if (ned) {
        observer.update_velocity_ned(velocity_us, {ned[0], ned[1], ned[2]});
    }
    return observer.valid();
}
```

## Frames and observer

Both cameras use X right, Y forward, Z up. Gyro and residual bias are in rad/s
in this frame. Matrix rows map these axes to east, north, up. Native Euler
angles satisfy `Rz(yaw) Ry(roll) Rx(pitch)`, with yaw positive left. The angles
describe the physical camera before any display or inverted-mount remapping.
Use the matrix near ±90° roll where pitch and yaw are coupled.

* A8 vehicle input is a scalar-first FRD-to-NED quaternion. Swapping X/Y and
  negating Z on both bases gives the vehicle RFU-to-ENU rotation. Append
  `Ry(π)` for an inverted mount, then `Rz(yaw) Ry(roll) Rx(pitch)` for the joints.
  Pieter's FRD 3-1-2 examples use the opposite yaw sign to the native encoder.
* MT11 uses `Rz(-heading) Rx(pitch) Ry(roll)`, the selected mounting rotation
  from the reconstructed MT11 geometry, then
  `Rz(j.z) Rx(-0.5181882381) Ry(j.y) Rx(j.x)`. Omitting this fixed tilt gives
  almost 30° error at nominal level. Unknown mount modes are rejected.

Both rotations advance with the same bias-corrected gyro. Pieter's proportional
term uses the skew part of `R_estimateᵀ R_measurement` with gain 0.1/s. The
Python example subtracts 0.001 times the error from bias each 0.1 s. The C++
integral gain is 0.01/s² multiplied by elapsed time, with a provisional ±0.25
rad/s bias limit per axis. Standalone uses the cross product of measured and
predicted up with gains 1/s and 0.05/s². The navigation term is proportional
only, with gain 0.25/s. These gains need validation on real hardware.

## Tests

Run `python3 -B tests/test_encoder_attitude.py -v` for synthetic mode changes,
timing, dropout, bias recovery, both joint geometries and delay experiments.
To include the step-by-step Python comparison, point the environment variable
at the directory containing Pieter's `gimbal_attitude.py` and `rotmat.py`.

```sh
GIMBAL_PYTHON_ESTIMATOR=../Estimator python3 -B tests/test_encoder_attitude.py -v
```

The Python comparison checks all nine matrix entries and three bias components
over 200 steps of 0.1 s with a reference every 0.2 s. Separate tests cover
1, 3.2 and 4 kHz, turns through the yaw wrap and all four MT11 mounts.
