# Timing of aircraft data in the encoder attitude observer

**Keep the original attitude and velocity times separate.** Use the attitude
observer without velocity if the velocity epoch is unknown. A newly delivered
position packet may contain an old velocity. Differentiating that stream at
delivery times creates fictitious acceleration.

## What to timestamp

* Map each source clock to local monotonic time. Account for wrapping counters
  and restarts. Subtract the residual estimation delay for that signal if known.
  The difference between the tick time and this epoch includes transport,
  queueing and sampling phase. Do not subtract transport delay again.
* ArduPilot at `f553e6f510e` publishes current EKF3 output predictions
  (`AP_NavEKF3_core.cpp`, output propagation from line 816). The internal
  delayed fusion horizon is not the age of the published solution.
  `GCS_Common.cpp::send_autopilot_state_for_gimbal_device` sets both estimated
  delay fields to zero. That provides no measurement of residual lag. Validate
  velocity status because that sender can substitute zeros for unavailable data.
* The SIYI backend in `AP_Mount_Siyi.cpp::send_attitude_position` uses one
  send timestamp for both messages. The MAVLink camera path accounts for
  `q_estimated_delay_us` while [queuing attitude](../camera_app/src/protocol/mavlink_server.cpp#L2279).
  But the [relay](../camera_app/src/protocol/mavlink_server.cpp#L3914)
  stamps the outgoing pair with its current time and can reuse the last position
  for up to 1.5 s. The [packer](../camera_app/src/protocol/siyi.cpp#L104)
  uses that time for both packets. The [A8 MCU parser](../gimbal_mcu/protocols/link.cpp#L812)
  keeps attitude receipt time. It currently exposes no velocity record to the controller.
  Carry the original sample epochs through the link before enabling navigation
  on this path. Do not decide freshness by whether velocity values changed.
* Position coordinates have no direct role in the rotation observer. Their
  latency matters when position supplies velocity, and separately for pointing
  at a geographic target. For example, a vehicle moving at 22 m/s travels
  5.0 m in 226 ms. That displacement is not a 5 m attitude error.

## Attitude lag

For nearly constant vehicle angular speed, combining an old aircraft pose
with current joints produces an observation error roughly equal to angular
speed times age. At 60°/s and 35 ms that is 2.1°. The observer propagates
between observations with the camera gyro, so it does not repeatedly combine
a held aircraft pose with moving joints. Periodic errors are filtered. A
persistent offset can still enter the solution.

Optional rate prediction rotates the vehicle by the estimated body rotation
during the delay, before applying the mounting and current joints. Use measured
body rates from the same epoch. An earth-frame yaw speed, a commanded rate
or an old sample can make prediction worse. The default leaves it disabled.

## Velocity lag

The velocity difference estimates **mean** acceleration between two fixes.
At 5 Hz the midpoint is already 100 ms behind the newer fix. Comparing this
with instantaneous accelerometer data creates an error during changes of
acceleration, even with zero transport delay.

The class integrates measured specific force in ENU using its estimated
orientation. It retains 32 time bins of about 20 ms each. On receipt of
a new velocity sample it averages the force over the same interval as the
velocity difference, weighting partial bins by overlap. Subtracting the NED
velocity change converted to ENU and divided by elapsed time and gravity
leaves an estimate of up. A residual above 0.15 g, implausible magnitude or
incomplete history prevents that correction. The normalized direction supplies
tilt feedback in the current camera frame. Camera lever-arm acceleration,
vibration, bad timestamps and errors in the velocity estimate still matter.

## Reproducible timing test

Run `python3 -B tests/test_encoder_attitude.py -v`. The
[delay fixture](../gimbal_mcu/tests/encoder_attitude_delay.cpp) holds the camera
level using ideal joints, with 20° aircraft roll amplitude at 0.2 Hz, 0.25 g
north acceleration amplitude at 0.3 Hz, 1 kHz IMU, 10 Hz attitude and 5 Hz
velocity. Values below are RMS output errors over the last 60 of 90 seconds.

| Attitude experiment | Roll error |
| --- | ---: |
| No delay | <0.001° |
| 35 ms estimation or 35 ms transport | 0.0533° |
| 35 ms estimation plus 40 ms transport | 0.1156° |
| Same, predict only the 40 ms transport | 0.0527° |
| Same, predict all 75 ms with exact instantaneous rates | 0.0085° |

With on-time attitude and 75 ms velocity lag, pitch error was 0.0002° when the
lag was included in the velocity epoch and 0.1943° when hidden. These results
isolate timing errors with ideal sensors.

## Recorded motion experiment

A local MT11 flight log from 21 December 2026 contained 21,573 matched
attitude and position transmissions. The same position record was sent again
in 5,689 of 21,572 intervals. Median and 95th percentile aircraft attitude
minus position timestamps were 0 and 226 ms. Camera-to-MCU attitude **round
trip** was 14.1 ms median and 19.1 ms at the 95th percentile. These measurements
do not give the one-way delay or absolute error of the aircraft estimator.

To isolate timing sensitivity, the experiment used the logged aircraft attitude
and velocity packet values with the A8 geometry in the C++ class. Synthetic
joints cancelled the interpolated ArduPilot ATT trajectory, with an ideal
stationary camera gyro and specific force derived from XKF1 velocity. The
reference camera was fixed in ENU without travel limits. The experiment ran
at 1 kHz and excluded the first 30 seconds. It measures sensitivity to timing
and disagreement between logged streams. It cannot establish physical pointing
accuracy or independently measure ArduPilot's estimation delay.

| Additional age | Attitude alone | With logged rate prediction | Velocity at source epoch | Velocity stamped at receipt |
| --- | ---: | ---: | ---: | ---: |
| 0 ms | 0.081° | 0.081° | 0.070° | 0.134° |
| 35 ms | 0.097° | 0.127° | 0.076° | 0.165° |
| 75 ms | 0.152° | 0.202° | 0.139° | 0.213° |

All values are RMS tilt error. Both velocity columns omit rate prediction.
At 35 ms, correctly timed velocity enabled navigation for 90% of ticks.
Re-stamping fixes reduced that to 57%. The recorded rates made prediction
less accurate, unlike the ideal rates in the synthetic test.

## A8 execution budget

A disposable Cortex-M4F pointing fixture ran 12,000 ticks with a 1 kHz observer,
50 Hz vehicle input, synthetic zero velocity, and a 35 ms velocity delay.
At 144 MHz, the worst estimated tick across the flash models was 105.7 µs
without prediction and 105.8 µs with prediction when calling the observer
directly after `read_joints()`. A separate non-inlined helper gave 120.0 µs
in both cases, right at the fixture's 120 µs target. The builds added about
4.8 KiB of text and 688 bytes of BSS including instrumentation.

These estimates depend on code placement. Before a small change to velocity
timestamp rejection, the same fixture gave 120.4–120.5 µs for direct calls
and 105.7–105.8 µs with the helper. The worst tick was in a different phase
from the observer. Measure the final build on hardware including I/O,
interrupts and logging before control use.
