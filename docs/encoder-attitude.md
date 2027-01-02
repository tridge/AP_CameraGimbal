# Vehicle and encoder aided camera attitude

[Encoder_Attitude](../gimbal_mcu/core/encoder_attitude.h) is a standalone C++17 port of
Pieter van Goor's `gimbal_attitude.py`. It can run alongside the existing estimator on
an A8-mini or MT11 gimbal MCU. It needs the calibrated camera gyro, all three calibrated
joints, a known mounting and a trustworthy vehicle attitude including heading. The
stock Linux camera interface alone does not supply these synchronous signals.

The gyro tracks short-term motion. Vehicle attitude combined with joint geometry
constrains drift without treating vehicle acceleration as a tilt. A bad encoder zero,
misaligned mount, delayed vehicle attitude or heading reset also affects the estimate.
With no vehicle updates there is no absolute reference, even for tilt. Keep the existing
IMU estimator and sensor checks available for startup and link loss.

## Calling sequence

Keep one instance per camera. Use monotonic local microseconds and radians. On each
good gyro tick call `integrate` first. On each new, healthy vehicle frame call the board
update once, after aligning the vehicle and joint data to the current tick. In
particular, compensate transport delay upstream or skip frames with significant skew.
A 50 ms mismatch during a 100°/s turn can produce a 5° observation error. The timestamp
rejects old or repeated packets. The class does no time alignment or history replay.

For the A8 review branch, compile the two core files alongside `Stabiliser`. Run the
observer at 1 kHz immediately after `read_joints()` in `Stabiliser::control`. This
uses fresh joint data on a lighter phase of the 4 kHz loop. Keep the existing
rail, calibration and vehicle quality checks. Assuming the samples are aligned and
`observer_` is a member of type `Gimbal::Encoder_Attitude`, the call looks like this.

```cpp
const auto &w = imu_.gyro_rads();
const auto &fc = input.aircraft;
if (observer_.integrate(input.time_us, {w.x, w.y, w.z}) &&
    fc.valid && mount_ != Mount::UNKNOWN &&
    vehicle_.fresh(input.time_us) && vehicle_.current(input.time_us)) {
    observer_.update_a8(fc.time_us, fc.quaternion_wxyz, joint_rad_, mount_ == Mount::INVERTED);
}
```

For MT11 the local controller reconstruction is C. At 3.2 kHz use the calibrated gyro, the result of
`mt11_joints(encoder, zero)` and the pitch, roll, heading array from `mt_select`.
Store `fc_sample_us` when the selected MAVLink or SDK attitude arrives. A cached
`mt_select` result can remain true for many ticks. Retain that frame's timestamp.
The following C++ wrapper suits one camera. Expose its declaration to C with
`<stdint.h>` and `<stdbool.h>`. In a multi-camera simulator, give each controller
its own instance.

```cpp
static Gimbal::Encoder_Attitude observer;

extern "C" void mt11_observer_reset()
{
    observer.reset();
}

extern "C" bool mt11_observer_tick(uint64_t now_us, uint64_t fc_sample_us,
                                   const float *w, const float *pry, float x, float y,
                                   float z, unsigned mount, bool external)
{
    if (observer.integrate(now_us, {w[0], w[1], w[2]}) && external) {
        observer.update_mt11(fc_sample_us, pry, {x, y, z}, mount);
    }
    return observer.valid();
}
```

Reset at boot. In `controller_irq`, after `mt_select`, use
`mt11_observer_tick(now_us, fc_sample_us, imu->gyro_rad_s, pry, j.x, j.y, j.z, s->mount, s->external)`.
Use a hardware timestamp or convert the total tick count to microseconds.
Rounding every 312.5 µs interval to 312 µs introduces drift.

Log `rotation()`, `attitude()` or `bias_rad_s()` only while `valid()` is true.
A rejected observation leaves the previous reference in use. The observer drops
validity after 300 ms without a fresh source frame, on invalid gyro data, reversed
or repeated clocks, steps over 100 ms or increments over 0.5 rad. These are outer
sanity bounds. Keep tighter firmware deadlines. The next accepted observation
seeds attitude and clears bias, so reacquisition can step. Call `reset()` after
a mounting, calibration, clock epoch or heading reference change. Keep output out
of the motor loop until recordings establish alignment, continuity and CPU margin.

## Frames and algorithm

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

The estimated and measured rotations both advance with the bias-corrected gyro.
Only the estimate receives proportional correction from the skew part of
`R_estimateᵀ R_measurement`. The rotation error signal vanishes at exactly 180°,
another reason to seed from a trusted frame. The gain is 0.1/s. The Python example
subtracts 0.001 times the error from bias every 0.1 s. The port uses 0.01/s² times
the actual timestep, with a provisional ±0.25 rad/s per-axis bias limit. These are
starting values for comparison. There is no automatic rejection of physically
implausible but finite observations.

## Checks

Run `python3 -B tests/test_encoder_attitude.py` for the six Python geometry examples,
four MT11 mounting fixtures, timing and invalid-input cases, a dynamic reference
checkpoint and 150 s stationary bias tests at 1, 3.2 and 4 kHz with 20 Hz aiding.
The 3.2 and 4 kHz turning tests cross the yaw wrap repeatedly while estimating
a 0.01 rad/s gyro bias.
For a sample-by-sample comparison, point the optional test at the directory
containing the original `gimbal_attitude.py` and `rotmat.py`.

```sh
GIMBAL_PYTHON_ESTIMATOR=../Estimator python3 -B tests/test_encoder_attitude.py -v
```

The comparison covers 200 steps of 0.1 s with a new reference every 0.2 s and
checks all nine matrix entries and three bias components. It exercises the equations
at the Python example's timestep. MCU rate tests use the time-scaled gain.

On the A8 review branch at `3429d39a`, the synthetic Cortex-M4F pointing
fixture ran 12,000 ticks with 50 Hz vehicle input. At 144 MHz the largest
estimated tick with prefetch was 117.5 µs originally, 129.8 µs with the observer
in `Stabiliser::estimate`, and 117.5 µs with it just after `read_joints()`.
The last placement raised the cost of that phase from 85.8 to 101.2 µs.
The fixture's target is 120 µs. These counts include a validity counter and
exclude logging, interrupts and physical sensor I/O. Measure the full board
build under load before relying on this margin.
