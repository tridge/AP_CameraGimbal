# Gimbal MCU development

Start with the [portable controller specification](../docs/gimbal-mcu.md) and
[ordered build and test plan](../docs/gimbal-mcu-plan.json). These describe
planned work. The tests and code available today are described below.

This is the experimental controller inside AP_CameraGimbal. Run its tests from the
repository root. They need a host C and C++ compiler, Python 3, Make and, for the core
and profile tests, the GNU Arm toolchain. Set `GIMBAL_ARM_PREFIX` if it is not in
`/opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-`.

```sh
make -f tools/dev.mk gimbal-mcu-test              # six baseline tests
make -f tools/dev.mk gimbal-mcu-core-test         # controller rules, mutants, Cortex-M4F compile
make -f tools/dev.mk gimbal-mcu-profiles-test     # profiles, linker maps, resource limits
make -f tools/dev.mk gimbal-mcu-closed-loop-test  # A8 frames through controller and mechanics
make -f tools/dev.mk gimbal-mcu-review-test       # past defects, model comparison, fuzzing
```

The last three write `build/gimbal_mcu/<run_id>/<task>/report.json` with a log, maps and
traces. Replay a recorded run with `python3 -m gimbal_mcu.sim.trace <trace.ndjson>`.

## Controller

[core/controller.h](core/controller.h) is the public interface. The caller owns each
`Gimbal::Controller`, calls `init`, steps it until READY, calls `arm`, then supplies one
sample and at most one command per tick. Rules worth knowing before changing it

- Any failed check on a present axis inhibits all axes in that tick and latches.
  `clear_fault` returns to the checks. Arming is a separate request.
- A command describes the whole motion. Axes it does not select hold.
- Motion stops at the command's own expiry. The lease lasts longer, and its expiry
  inhibits. `KEEP_ALIVE` extends the lease but never the motion.
- A command received before the arm, or older than the last accepted one, is refused.

One algorithm is compiled in: `pid_min` for torque, `pid_voltage` for a signed motor
voltage or `servo_min` for position servos. Both PIDs call the C11 [axis_pid.c](axis_pid.c),
which stays the numerical reference, but each refuses the other's gains. Board profiles
under `boards/` hold every hardware number. All current profiles are synthetic.

## Runaway and stall protection

[core/monitor.h](core/monitor.h) compares each joint with the demand it was given. Torque
and voltage profiles without these thresholds are rejected. Each fault inhibits all axes.

| Fault | Meaning |
| --- | --- |
| `OPPOSED` | Our own demand drives the joint the wrong way, e.g. a reversed motor |
| `SENSOR_MISMATCH` | Measured speed contradicts the change in measured angle |
| `OVERSPEED` | Measured speed is beyond the profile's limit |
| `STALLED`, `TRACKING` | Something held the joint away from its target for a minute at reduced demand |
| `OVERLOAD` | High demand for about three minutes, to protect the motor from heat |

A joint that moves against its demand may also be pushed by wind or a hand. To tell the
two apart, the monitor turns the demand around for a few milliseconds. A wrongly driven
joint brakes and comes back, and the fault latches. A pushed joint speeds up, and normal
control returns.

While drives are enabled, no demand moves faster than the profile's speed limit. A mode
change or an expired command therefore continues from the present setpoint, even if the
joint lags behind it.

Arming needs `Sample::calibrated_axes` for every fitted joint. Without it the controller
waits in CHECKS and names the joints in `Output::uncalibrated_axes`.

A joint that is held or kept far from its target is degraded, not faulted. It keeps trying
at reduced demand, with its setpoint close to the joint, and goes back at normal speed once
it is free. No new arm is needed. `Output::degraded_axes` and `degraded_reason` report it.
Full demand remains available to brake a joint that moves faster than the speed limit.

An optional start-up check limits demand after each arm until the joint follows a demand
or holds its pose. Holding still is weak evidence, so the other checks stay on afterwards.

What the stabiliser promises without the vehicle's attitude, and what it cannot do (simulated;
"stock" is stock's law in the same run):

| Run | Camera here | Stock |
| --- | --- | --- |
| 120 s turn at 17 degrees of bank | 0.9 degrees off, degraded after 2 s | 19 degrees off, reported good |
| 90 s turn at 45 degrees of bank, 0.3 deg/s gyro bias | 27 degrees off, degraded, right 3 s later | 27 degrees off, 3.6 degrees 3 s later |
| 10 s at 0.3 g along a line | 0.16 degrees off, 0.02 with the vehicle's attitude | 9.5 degrees off |
| Power-up during 0.3 g | 17 degrees off, degraded until the force is 1 g | 17 degrees off, reported good |

The second and fourth are physical limits. A bias that appears in the turn cannot be seen, and an
accelerometer alone cannot tell acceleration from tilt. Send the vehicle's attitude to avoid both.
A degraded horizon sets health `DEGRADED` in `6B/60` and `MAV_STATE_CRITICAL` in the heartbeat.

`Profile::timing` decides what a late tick means, and a board's watchdogs should follow it.
`BENCH`, the default, makes each one a fault. `FLIGHT` counts up to 5 ms, turns the drives off after
a longer pause until ticks were good for 20 ms, and faults beyond 50 ms or when more than 100 ms were
lost to pauses. Lost time is forgiven at 1 % of real time.

Know the limits. The bounds in [test_protection.py](tests/test_protection.py) hold for the
synthetic loads and gains, and count motion before inhibit only. A free joint coasts on.
A reversed joint resting on its stop within the stall error trips only once it is asked to
move further. A steady force above the degraded limit moves the joint to its stop. A throw
beyond the overspeed limit still latches. A disconnected motor looks like a held joint.

Not implemented yet: earth-frame control, which is refused, and the `pid_filtered` build.
Target tick time is unverified.

## Simulation

[MechanicalA8](simulation.py) reuses the [SITL gimbal](../sitl/gimbal_sim.py)
for A8 private UART framing, SIYI commands and mounting transforms. Targets, limits,
timeouts and torque come from the C++ controller. The host advances independent roll,
pitch and yaw joints in 1 ms steps. The controller sees only simulated sensors, which
can add bias, quantization, delay, jitter and dropouts.

The offline tuner searches a small grid per axis and scores integrated absolute
angle error. It rejects excessive overshoot and final error. It keeps the baseline
unless a candidate improves both the nominal response and a reversed step with
25% more inertia. Tests check a third load independently.

All gains and mechanical parameters are synthetic. The model omits axis coupling,
gravity imbalance, base motion, dry friction and motor electronics. The test targets
have no motor output or flashing path. The default SITL simulator and camera release
packages are unchanged.

## Protocol layer

`protocols/link.h` is the whole interface: bytes in, normalised motion requests and
paced bytes out, for the camera link and the external connector. `protocols/adapter.h`
and `protocols/core_settings.h` are the only files that know the controller's records. The layer checks the form of a
request and its address, never arming, ownership or limits.

```sh
make -f tools/dev.mk gimbal-mcu-protocol-test                      # about a minute
FUZZ_ROUNDS=2000 gimbal_mcu/tests/run_protocol_tests.sh            # quick
make -f tools/dev.mk gimbal-mcu-links-review-test                  # cases of the independent review
```

Expected bytes come from `sitl/gimbal_sim.py`, pymavlink, the SIYI manual and one A8
capture. Regenerate them with `tests/make_protocol_vectors.py`.

- A request lives 500 ms for rates and 5 s for angles, then expires. Rates must be repeated.
- Control: any vehicle request, a stop included, takes it at once. The camera link (camera, web,
  tracking) may take it only 5 s after the vehicle's last request, and never from a diagnostic session.
  An autopilot that streams targets, even zero rates, keeps it. Polls and replies only keep the motors
  powered. A camera stop cannot end a vehicle's move, because the camera program sends stops by itself.
  `6B/63` releases the motors whoever is in control: call `take_disarm()` before each controller step.
- SDK `08` uses the native preset numbers. Lock and follow can be selected once stabilised. Joint
  control always answers FPV. Replies state the mode in use.
- MAVLink stays silent for 3 s after the first autopilot heartbeat, to hear other vehicles. An autopilot
  that addresses this gimbal wins over one that does not. Only that autopilot (component 1) may steer.
  Where several vehicles are in radio range, configure the system ID.
- SDK `01` gives the camera's own version, or zero until it is known. ArduPilot is not healthy before
  that, nor with a camera build that has no version number.
- Like stock, SDK `41` and `80` and `6B/1F` get no answer. SDK `25` is refused, as nothing is streamed.
  Stock answers `6B/14` with 0. Its meaning is unknown, so it is left unanswered here.
- Roll, pitch or yaw lock makes a request earth-frame, which the controller may refuse.
- No serial request can enter the loader, which listens on USB only.
- The heartbeat's `custom_mode` carries the controller's fault bits.
- `6B/60`, `61` and `62` follow `include/apcam/gimbal_mcu_link.h`. Only the speed and acceleration
  limits can be written, downwards from the profile. Writes are refused while armed, in fault or updating.
- A 16-bit checksum accepts about one damaged frame in 65,536. Nothing above it can tell.
