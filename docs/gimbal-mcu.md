# SIYI A8 Mini • Camera and gimbal firmware

**Builder specification 1.0 • AP_CameraGimbal • First target SIYI A8 Mini**

> Build one release for both processors, installed from microSD with one USB step for the gimbal MCU. Run the AP_CameraGimbal
> application on the Linux camera processor and a new ArduPilot-compatible
> controller on the gimbal MCU. Keep one existing camera web interface for
> people and automation. Prove the complete system in simulation and then on
> an authorized test unit. Report precisely what passed and what remains blocked.

This file replaces the previous gimbal MCU specification and task list in the
starting checkout. Use this file as the source of requirements. The builder
needs only this file and the source repository.

[Build order](#start-here) · [Camera interface](#1-ownership-and-boundaries) ·
[Controller](#2-c-interface-and-timing) · [Renode integration](#renode-integration-testing) ·
[Installation](#8-microsd-installation-and-release)

## Definition of done

1. Starting from a supported **stock** A8 Mini, the user installs the camera
   application from a microSD card, then the gimbal MCU image over USB. On
   2027-01-02 the owner chose microSD as the preferred method, replacing the
   USB-only requirement. Guided power cycles are acceptable. No web upload,
   Ethernet connection, case opening or debug adapter is needed.
2. Remove the card and USB, then cold boot. Read back both running firmware versions.
   Demonstrate live video, zoom, photo capture and recording while the gimbal
   stabilizes and follows ArduPilot commands. The system operates without a PC.
3. From the existing camera server, a person and an automated client can each
   inspect status, configure supported settings, test controls and verify the
   same result. Keep the gimbal MCU a black box.
4. Demonstrate a second upgrade by the same route, recovery after interruption and restoration
   of the previous working pair with calibration intact. Deliver the source,
   installer, paired firmware archive, instructions and evidence listed in
   [section 8](#8-microsd-installation-and-release).

**First engineering risk — access to both processors.** Task 9 answered this
in simulation. microSD reaches the Linux processor and cannot reach a stock
gimbal MCU, whose factory loader answers only over USB. See
[section 8](#8-microsd-installation-and-release).

## Start here

- **Repository** [fredgaffey/AP_CameraGimbal](https://github.com/fredgaffey/AP_CameraGimbal/tree/gimbal-mcu)
  on branch `gimbal-mcu`. Starting reference `cf0f85058c62fcbb618ac54cbab94168f27821b8`.
  Preserve later work. Record the revision actually used.
- **Existing work** includes the Linux application, web service, camera SITL,
  a C11 axis PID, a Python mechanical model and six host tests. The replacement
  MCU firmware, Renode suites and paired installer remain to be built.
- **First command** from the repository root with Make, Python 3 and a C compiler

```sh
make -f tools/dev.mk gimbal-mcu-test
```

Use the current checkout or clone the branch if needed. Work through the
dependency table. Treat each row as an independently testable change.
The first useful demonstration is task 3. Continue through the release gates.
Start tasks 1 and 9 after task 0. If the USB path is blocked, continue tasks
1–8 and prepare offline fixtures for task 10. Only mark a task passed when
all of its prerequisites and checks pass.

| ID | Depends on | Work and acceptance | Make target in `tools/dev.mk` |
| --- | --- | --- | --- |
| 0 | — | Record revision, tools and six passing baseline tests. | `gimbal-mcu-test` |
| 1 | 0 | Test controller timing, arming, fault handling and deterministic replay. | `gimbal-mcu-core-test` |
| 2 | 1 | Exercise two board profiles, compile-time selection and resource limits. | `gimbal-mcu-profiles-test` |
| 3 | 2 | Drive the three-axis A8 plant through the C++ core in both orientations. | `gimbal-mcu-closed-loop-test` |
| 4 | 3 | Validate offline gains on independent loads and replay failures. | `gimbal-mcu-tune-test` |
| 5 | 3 | Verify Linux, ArduPilot SITL and browser/script parity. | `gimbal-mcu-integration-test` |
| 6 | 2 | Run inhibited Renode diagnostics RN-01 through RN-08. | `gimbal-mcu-renode-test` |
| 7 | 3, 6 | Couple the compiled controller to mechanics, RN-09 through RN-11. | `gimbal-mcu-renode-plant-test` |
| 8 | 4, 5, 7 | Run all twelve end-to-end scenarios RI-01 through RI-12. | `gimbal-mcu-renode-integration-test` |
| 9 | 0 | Start early. Establish the microSD and USB paths and recovery, USB-01 through USB-03. | `gimbal-mcu-sd-test`, `gimbal-mcu-usb-capability-test` |
| 10 | 8, 9 | Build the production port and paired package. Test USB-04 through USB-06. | `gimbal-mcu-usb-package-test` |
| 11 | 10 | Check physical acceptance records USB-07 through USB-09. | `gimbal-mcu-usb-evidence-test` |

Only the task 0 target exists at the starting reference. Implement the others
with their tests. Run each as `make -f tools/dev.mk <target>`. Tests default to
simulation or recorded evidence. Task 11 checks a completed bench report and
must never initiate a flash. The specification itself authorizes no device
access, motor movement or publication.

## 1. Ownership and boundaries

| Component | Responsibility |
| --- | --- |
| Vehicle running ArduPilot | Gimbal manager, pilot and mission commands, aircraft state |
| Camera Linux processor | AP_CameraGimbal camera application, imaging, video, network routes, existing web interface, logs and camera configuration |
| Gimbal MCU | External UART, MAVLink gimbal device, control arbitration, estimation, stabilization, sensors, actuators, calibration, limits and faults |
| Simulation | Virtual clock, sensors, mechanics, fault injection, traces and replay. Execute the same portable controller as the board. |

Keep public camera behavior compatible with the stock gimbal. Preserve default
SITL and camera-only packaging. Retain necessary platform components and list
them in the release notes. Replacing the camera and gimbal applications does
not require replacing the Linux kernel, ISP, root filesystem or bootloaders.

### One interface for people and AI

Extend the existing A8 server in `web/mt11-web.cpp` and `web/webroot/`.
Reuse its existing access checks, browser sessions, scripted client support
and request handlers. No additional roles, accounts, login, server or direct
browser-to-MCU connection. Keep client-visible behavior independent of MCU type.

| Existing page | Required behavior |
| --- | --- |
| Status | Show both firmware versions, active mode, control owner, measured pose, health, faults and freshness. Mark unavailable readings stale. |
| Parameters | Show supported settings, units and bounds. Validate and save, then read back confirmed values. Preserve calibration and reject incompatible settings. |
| Live | Retain video, zoom, centre, bounded manual controls and stop. Respect ownership, disconnect expiry and takeover. |

Document how a scripted client uses those same handlers. Return stable field
names and explicit failures. Linux forwards supported operations through the
camera service. The MCU retains final authority over physical limits, faults
and command expiry. Reading or saving settings never arms or moves a drive.

**Task 5 acceptance.** Change a setting in the browser and read it back from a
script. Reverse the direction, restart and verify persistence. Reject an invalid
change without altering the last good value. Test overlapping pilot and browser
commands, disconnect during motion, stale data and reconnection. A retry must
never replay a motion request or write a setting twice.

### Source layout

Keep `gimbal_mcu/core/` portable. Put abstract interfaces in `hal/`, reusable
sensor and drive code in `drivers/`, hardware selection and startup in
`boards/<name>/`, protocol adapters in `protocols/`, models in `sim/` and
fixtures in `tests/`, all under `gimbal_mcu/`. Keep Linux and web integration
in the existing `camera_app/` and `web/` trees.

## 2. C++ interface and timing

Use **GNU C++17** with `-fno-exceptions -fno-rtti`. Follow the
[ArduPilot style guide](https://ardupilot.org/dev/docs/style-guide.html).
Use four spaces, lower-case functions and variables with underscores,
capitalized class names separated by underscores and scoped enums. Keep the
core independent of an OS, vendor headers, heap allocation and the C++ standard
library. Compile the existing `gimbal_mcu/axis_pid.c` as C11 with a thin
C-linkage adapter. Keep it as the numerical reference. Use Python for host
tests and simulation. Never maintain separate host and board control laws.

| Quantity | Convention |
| --- | --- |
| Angle, rate, acceleration | `angle_rad`, `rate_rads`, `accel_radss` |
| Time and frequency | Monotonic `uint64_t now_us`, `timeout_ms`, `dt_s`, `sample_hz` |
| Frames and axis order | Frame before unit, e.g. `gyro_body_rads`. Roll, pitch, yaw internally. Scalar-first MAVLink quaternions. |
| Degree boundaries | `pitch_deg`, `rate_degs`, `angle_cd` for hundredths. SIYI fields in tenths use explicit raw counts. |
| Mechanical torque | `torque_nm` for N·m, a project convention |

Convert once at the boundary. Test both signs, 900 SIYI angle counts → 90° →
π/2 rad and nearest-count round trips. At π rad/s, an unconstrained 1,000 µs
tick advances by 0.00314159 rad within 1e−7 rad.

### Portable tick contract

Implement a caller-owned `Gimbal::Controller` with explicit initialization,
arm, disarm, fault clear and `step(now_us, sample, command, output)`.
Each instance owns its state. Test two instances interleaved.

| Record | Minimum fields |
| --- | --- |
| Sample | Timestamp, valid axes, angles and rates. Require valid timestamped aircraft attitude before earth-frame control. |
| Command | Source, receipt and expiry timestamps, mode, frame, axis mask, target angles and rates. A null command means no new request. |
| Output | Enabled mask, per-axis drive kind and corresponding torque, angular speed or position, fault bits. Zero position is a valid setpoint. |

1. Begin each tick inhibited. Snapshot complete inputs. Establish time on the first tick without enabling output.
2. Reject stale, future, reversed or non-finite active inputs. Check time ordering before unsigned subtraction. Enforce profile timing bounds. Never integrate across a missed deadline or reboot.
3. Apply travel, speed and acceleration limits before control. Clamp limited yaw and wrap continuous yaw only. Seed from the measured pose only when arming. While a drive is enabled, no mode change, expiry or takeover may move a demand faster than the profile's speed limit, so each continues from the present setpoint.
4. Publish all enabled axes together. A failure on any required axis inhibits every output in that tick. Explicitly disable unused channels in the driver.
5. Keep parsing, storage, logging and blocking operations outside the tick. Track saturation, dropped messages and overruns. Start simulation at 1 ms. Measure real board deadlines separately.

## 3. Drivers and board profiles

Every driver instance carries its own context and a typed operations table. Board code
owns bus arbitration, interrupts, DMA and peripheral setup. The core consumes calibrated
samples and produces setpoints. A driver failure propagates a fault and a timestamp.

| Interface | Minimum operations and semantics |
| --- | --- |
| Clock | Monotonic time and tick scheduling. Tests advance time explicitly. |
| IMU | Initialize, identify, fetch timestamped gyro and acceleration with validity, report health and temperature if available. |
| Joint feedback | Timestamped joint angle, speed, validity and calibration revision. Declare continuous or limited travel. |
| Actuator | Describe supported demand type and limits, inhibit, explicitly enable, apply bounded demand and report faults. |
| Transport | Nonblocking bounded receive and transmit queues, overflow counters and connection status. |
| Storage | Read, stage, verify, commit and restore a versioned record. A read-only implementation must reject writes explicitly. |

Declare axis presence, actuator kind, units, travel, sensor dependencies, orientation,
timing and output bounds per profile. Reject contradictory descriptors at startup.
Board pin assignments and torque scaling remain unknown until independently verified.

| Proposed profile | Purpose | Allowed output |
| --- | --- | --- |
| `sim_a8` | Three axes, A8 transforms, synthetic inertias | Torque into simulation only |
| `sim_two_axis` | Pitch and yaw with position servos, no roll | Simulated position only |
| `siyi_a8_diag` | Synthetic Cortex-M4 startup, timestamps and read-only diagnostics pending N32G4FR verification | Permanently inhibited |
| `sim_a8_renode` | Simulation-only Cortex-M4 and host plant | Synthetic torque mailbox only |

A torque actuator can use the existing axis PID. A velocity actuator needs a bounded
rate demand. A position servo receives a bounded position target. Never reinterpret
torque as position or close a second inner loop over a servo without a validated model.
Current control, commutation and PWM remain drive-specific. Autotune must refuse
unsupported drive types.

### Resource budgets and algorithm selection

Keep three decisions separate. A board describes the processor and available memory.
A mechanism describes joints, sensors and drives. A build selects algorithms that
meet both sets of constraints. The same algorithm can serve several MCU families.
Two boards with the same MCU can have completely different mechanisms.

| Proposed build | Selected control path | Excluded work |
| --- | --- | --- |
| `servo_min` | Limited trajectory and position output for `sim_two_axis` | Torque PID, estimator requiring an IMU, tuner, long trace buffer |
| `pid_min` | Calibrated angle and rate input, bounded torque PID for `sim_a8` | Optional filters, on-device optimization, long trace buffer |
| `pid_filtered` | Same torque path with a specified rate filter and bounded diagnostic ring | Offline search remains on the host |

Use compile-time source selection with a small, typed controller interface.
Keep only the selected state in each axis instance. Avoid a union sized for the
largest algorithm or a global table that forces every implementation to link.
For each implementation declare its ID, version, drive type, input requirements,
numeric format, valid sample periods, state bytes, scratch bytes and gain schema.
Changing algorithm or numeric format invalidates incompatible stored gains.
Start with the existing floating-point PID. Add fixed-point only if measured cost
justifies it, with explicit scaling, overflow tests and float reference vectors.

The board declares executable flash after reserved regions, usable RAM per bank,
stack allowances, clock rate, FPU/ABI, control period and time reserved for
interrupts and other tasks. Specify limits in bytes and microseconds. A host
simulation may use synthetic limits. Missing physical limits mean **unverified**.
No processor name alone establishes timing or memory capacity.

1. Reject unsupported sensor, drive, precision, timing and feature combinations
   during configuration. Publish selected features and rejection reasons in JSON.
   Never silently change gains, algorithms or control frequency.
2. Check the linked ELF and map per memory region. Count code, constants, vectors
   and initialization images in flash. Count live data, BSS, DMA, queues, scratch,
   worst nested stacks and reserved headroom in RAM without double counting.
   An object file alone cannot establish fit.
3. Measure the longest observed tick under sensor, interrupt and link load.
   Check it against the control deadline after subtracting reserved time.
   Report measured maxima and overruns. Host and Renode time do not qualify
   physical deadlines. Require target timing and stack evidence before release.
4. Run identical command and fault traces across compatible variants. Require
   equal state transitions, inhibits and limit handling. Compare dynamics against
   per-profile bounds. Check maps for excluded symbols and fail a test fixture
   over budget by one byte or one microsecond. Also test equality at the limit.

Every build keeps command expiry, validity checks, fault handling, explicit inhibit
and output limits. A smaller device may drop diagnostics or optional algorithms.
If mandatory behavior cannot fit, reject that build.

## 4. Operating states

| State | Entry and exit | Drive policy |
| --- | --- | --- |
| BOOT | Reset clears queued commands and controller memory. Enter CHECKS. | Inhibited |
| CHECKS | Validate profile, calibration, timing and samples. Enter READY or FAULT. Wait here while a joint is uncalibrated. | Inhibited |
| READY | Accept diagnostics and explicit arm with fresh inputs. Latch the current pose before enabling control. | Inhibited |
| ACTIVE | Hold, angle, rate or recenter. On disarm clear all setpoints and integrators, and publish one inhibited tick before the next arm. | Only validated axes |
| FAULT | Record cause and inhibit. Require an explicit clear, repeat CHECKS, then require a new arm. | Inhibited |
| UPDATE_PENDING | Enter only after disarm, discard motion requests and preserve diagnostics if update entry fails. Record every fault except a late tick, since flash writes pause the loop. | Inhibited |

An expired rate command must stop integrating immediately. On an expired control
lease, inhibit and require rearming. Link recovery must never replay a queued motion
request. A healthy mode change or expiry keeps the present setpoint and obeys the
speed limit, even if the joint lags behind. After a stop, refuse other motion with the
same receipt time. Any drive failure, also of a drive the profile does not use, latches
and inhibits all axes.
Disarm and fault handling outrank every control source. Use a single active source
lease with explicit takeover, source identity and a local expiry. Reject competing
motion requests while the lease is active. An owner whose target is refused for its frame,
missing attitude or missing heading keeps its lease, so the joints stay held. Such a message never starts
or extends motion. If it takes control from another source, it also ends that source's motion. Keep camera operations independent.

## 5. Linux and ArduPilot compatibility

Run the established regression suites in addition to task 5 after installing
their dependencies. They use existing simulators. Record which controller is
actually selected in every new test.

```sh
make -C camera_app mcu-uart-test
make sitl-test CAMERA=a8
make -f tools/dev.mk ardupilot-mavlink-test
```

### Camera-side references

Use the SIYI MT11 work as camera-side compatibility references for A8.
Keep MT11-specific behavior capability-gated. The references below do not
supply a verified motor controller for the A8.

| Reference | Reuse or test |
| --- | --- |
| [Tridge’s pr-gimbal-mount](https://github.com/tridge/AP_CameraGimbal/blob/cc743af99e30ffe43b0ca381a6b4857ff7d6f185/camera_app/src/backends/mt11/control.cpp#L413-L438) and [stop behavior](https://github.com/tridge/AP_CameraGimbal/blob/cc743af99e30ffe43b0ca381a6b4857ff7d6f185/camera_app/README.md#L355-L371) | Native rate commands and release on loss of control |
| [pr-gimbal-encoders](https://github.com/tridge/AP_CameraGimbal/blob/1f2311ad7b0f99409943603c33aa70ef3b7371af/camera_app/README.md) | Raw joint samples, subscription ownership and GENC logging |
| [pr-gimbal-vehicle-state](https://github.com/tridge/AP_CameraGimbal/blob/3b3cfc0bf4d710203f6f386775e25cf5d17066d0/camera_app/README.md#L282-L302) | Vehicle state forwarding, age limits and direct-link selection |
| [Upstream snapshot](https://github.com/ArduPilot/AP_CameraGimbal/blob/76069f92609cf415f3aca6bf805ab5ba61f4ac32/camera_app/README.md) | Already documents GENC and MAV_GMB_STATE. Check the chosen base before adding code. |

Keep fork-specific behavior in compatibility fixtures until verified on the chosen
base. Preserve the source revision with each fixture. No branch merge is implied.

### Private link and camera routing

Use the [Linux backends](https://github.com/fredgaffey/AP_CameraGimbal/tree/cf0f85058c62fcbb618ac54cbab94168f27821b8/camera_app/src/backends) and [current simulator](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/sitl/gimbal_sim.py)
as compatibility references. Keep the protocol version independent of the control
profile. The following are settings for fixtures, never instructions to open ports.

| Property | [A8](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/include/apcam/target_a8.h) | [MT11](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/include/apcam/target_mt11.h) |
| --- | --- | --- |
| Private UART, 230400 8N1 | `/dev/ttyS1`, v2 | `/dev/ttyAMA3`, v3 |
| Linux → MCU IDs | `2C → 2E` | `34 → 2E` |
| Native rate command, hex | `6B/06` | `11/9A` in mount branch |
| Joint limits, degrees | Pitch −90…25, yaw −135…135 | Pitch −90…30, continuous yaw |

1. Replay A8 startup `6B/14`, `15`, `17`, telemetry request `6B/0D`,
   attitude `6B/50`, preset `6B/07` and SIYI tunnel `6B/16`.
   Exercise SDK `07` rate, `08` center, `0D` pose and `0E` absolute yaw then pitch
   in tenths of degrees. Validate both orientations against independent wire examples
   using the [shared transform definitions](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/include/apcam/gimbal_transform.h).
2. Preserve the [serial routing contract](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/camera_app/README.md). The MCU owns the
   external 115200 port. Deliver camera MAVLink bytes to Linux via `6B/3F` and
   return replies via `6B/35` with `0A` acknowledgement. Bound reassembly, pace
   fragments and prevent telemetry interleaving within one fragmented packet.
   Test duplicate delivery, truncated frames, wrong destination, bad checksum,
   full queues and recovery with a valid packet. Execute delegated camera requests once.
3. Replay the mount branch's two native zero-rate sends at startup and on release,
   including a failed send and retry. Test ROI expiry at 150 ms, operator takeover,
   disconnect and one second of UniGCS inactivity. A public stop alone may leave a
   private command active. Drop both native stops and verify local lease expiry.
4. For the MT11 encoder capability, request `25 03 06` at 50 Hz and decode the first
   three signed little-endian 16-bit values of `26` as yaw, pitch and roll in tenths
   of degrees. Log joint angles in degrees as `GENC` separately from stabilized pose.
   While streaming, poll `0D` for pose. Test subscriber refresh every second,
   expiry after three seconds and no unsolicited raw delivery. Keep this capability
   off on A8 until demonstrated.
5. Select exactly one aircraft-state source. Disable Linux `MAV_GMB_STATE` when
   the MCU receives direct flight-controller state. For the Linux path test a
   20 Hz ceiling, `AUTOPILOT_STATE_FOR_GIMBAL_DEVICE` preference, `ATTITUDE` fallback
   after 250 ms, and `22` with body rates younger than 300 ms. Send `3E` position
   and NED velocity only for `GLOBAL_POSITION_INT` younger than 1.5 s. Test each
   boundary before, at and after expiry. Never extrapolate stale aircraft state.

### ArduPilot SITL acceptance

Use [MAVLink Gimbal Protocol v2](https://mavlink.io/en/services/gimbal_v2.html)
and its [device message definitions](https://mavlink.io/en/messages/common.html#GIMBAL_DEVICE_SET_ATTITUDE).
Start the test vehicle with MAVLink 2, `MNT1_TYPE=6` and `CAM1_TYPE=6`.
Assert a single gimbal device heartbeat at 1 Hz, discovery via
`GIMBAL_DEVICE_INFORMATION`, correct capability flags and independent camera
discovery. Verify reconnect after Linux restart without stale motion.

Exercise `GIMBAL_DEVICE_SET_ATTITUDE` with a unit quaternion and ignored rates,
then an ignored quaternion and finite angular rates. Handle retract before examining
ignored fields. Decode protocol NaN sentinels at the adapter boundary. Reject
unsupported combinations explicitly. Check actual `GIMBAL_DEVICE_ATTITUDE_STATUS`
against measured motion, yaw frame flags and injected faults. Rotate the simulated
vehicle under a fixed earth-frame request to distinguish lock from follow.
Require a separate test for unavailable earth-frame estimation. Run a camera
operation during motion and verify one response with no controller stall.

## 6. Mechanical simulation and offline PID tuning

Keep [MechanicalA8](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/gimbal_mcu/simulation.py) as a protocol and plant adapter.
Move trajectory and control into the portable C++ tick so host and MCU execute one
controller. The plant advances from actual output. Disabled torque produces free
decay. Model servo response separately. Keep ground truth inaccessible to the
controller except through simulated sensors. Use a virtual clock for all timeouts.

The current model integrates independent joints every millisecond with inertia,
viscous damping and a disturbance. First add sensor bias, quantization, transport
delay, jitter, dropouts and hard stops. Then add coupled axes, gravity imbalance,
base motion, friction and actuator lag. Compare free decay and constant-torque
cases against analytical solutions before using the plant for gain selection.
Check convergence with half the integration step at the same control frequency.

**Offline acceptance for the synthetic torque profiles**

- Keep the current 18 candidates per axis, one-second +10° trial and 0.003 N·m
  disturbance over [500, 540) ms. Minimize integrated absolute error in rad·s.
  Reject non-finite results, overshoot above 15% or final error above 0.5°.
- Require improvement over baseline on the nominal case and a −8° step at
  125% inertia. Reserve +6° at 90% inertia for an independent regression test.
  Freeze holdout scenarios before searching. Report all failures, including an
  invalid baseline. Never accept a candidate solely because a baseline failed.
- Add saturation duration, peak rate, settling time and control effort to reports.
  Set per-profile thresholds before enabling new plant effects. Repeat with
  independent deterministic seeds. Reject unstable, limit-violating or regressing
  candidates. Preserve previous gains when no valid improvement exists.
- Save proposed gains with algorithm and plant versions, units, sample period,
  profile hash and scores. No automatic parameter write or physical excitation.
  Real hardware tuning requires a separate procedure and measured limits.

### Renode diagnostic specification

**Task 6 · requires task 2.** Run the real cross-compiled controller
on a simulated Cortex-M4. Verify boot, interrupt scheduling, UART handling, fault
latching and drive inhibition. Task 7 separately tests motion in the mechanical
model. Neither task requires a physical device or a vendor image.

Use the [Renode platform description](https://renode.readthedocs.io/en/latest/basic/describing_platforms.html),
[Robot Framework test runner](https://renode.readthedocs.io/en/latest/introduction/testing.html),
[virtual time](https://renode.readthedocs.io/en/latest/advanced/time_framework.html)
and [watchpoint hooks](https://renode.readthedocs.io/en/latest/basic/using-python.html).
Pin the tested Renode, Robot Framework and Arm GNU toolchain versions in the
test environment once the first passing run establishes a working combination.

#### Files and ownership

| Proposed path under `gimbal_mcu/` | Responsibility |
| --- | --- |
| `boards/siyi_a8_diag/` | Reset vector, startup, linker script, board descriptor and permanently inhibited output driver. No command may arm it. |
| `sim/renode/platform.repl` | CPU, interrupt controller, virtual timer, UART, memory, synthetic sensor input and monitored output registers. |
| `sim/renode/boot.resc` | Create an isolated machine, install monitors, load the ELF and wait for the runner. Never jump directly to main. |
| `sim/renode/diagnostics.robot` | Reset per case, advance virtual time, drive simulated UART bytes, inject faults and collect assertions. |
| `sim/renode/run.py` | Check prerequisites, invoke the suite with a timeout, extract ELF and map usage, compare traces and write section 7 evidence. |
| `sim/renode/platform.json` | Versioned addresses, source references, region sizes, IRQ assignments, timer frequency, UART settings and model fidelity. |

Start with a synthetic Cortex-M4 platform. For each peripheral record whether
it is modeled, substituted, stubbed or missing. Declare the CPU ABI, FPU,
endianness, vector base, reserved memory, stack and interrupt numbers. Generate
or verify the linker and emulator maps against that descriptor. Keep synthetic
values distinct from measurements. Require an independent source for each
N32G4FR-specific mapping before labeling the platform hardware-matched.

Compile the same GNU C++17 controller and C11 PID used in host tests. Preserve
a symbolized ELF, map and compiler flags. Load only the diagnostic ELF and start
through its vector table. Initialize RAM with a nonzero pattern to expose startup
errors. Check stack range and alignment, Thumb reset entry, initialized data,
cleared BSS and the first inhibited tick. Reject overlapping sections, writes
to reserved regions and unexpected unmapped accesses. Exclude all release,
flash, motor, commutation and physical PWM drivers from the diagnostic build.

#### Acceptance tests

The synthetic fixture uses a 1,000 µs tick. A test clock advances only through
Renode virtual time. Use a 60 s host timeout for each task 6 diagnostic case.
Record the effective time quantum and synchronize observations at completed
tick boundaries. The following checks are mandatory.

| ID | Stimulus | Required observation |
| --- | --- | --- |
| RN-01 | Cold boot twice in fresh machines, then warm reset during a partial UART message | Startup checks pass. Each boot starts a new epoch with no queued input, lease or integral carryover. |
| RN-02 | After startup, advance 1,000 timer periods and drain the last interrupt before the next period | Exactly 1,000 completed control ticks in sequence. Check the timer interrupt count independently of the firmware log. |
| RN-03 | Send a valid A8 diagnostic pose query through the virtual UART, then split it at every byte boundary | Exactly one reply per complete query with expected IDs, sequence and checksum. Incomplete prefixes produce no reply. |
| RN-04 | Inject bad checksum, truncated packet past parser timeout, wrong destination and queue overflow, then send a valid query | No motion or unintended reply. Check error counters, bounded recovery and a correct final response. |
| RN-05 | Deliver fresh samples, then samples at the configured maximum age and one microsecond beyond it | Accept the boundary. Latch a stale-sample fault on the first expired tick. Fresh input alone cannot clear it. |
| RN-06 | Delay one control interval beyond its limit, then restore timing and issue an explicit fault clear | No catch-up integration. Record the timing fault, repeat checks and remain disarmed. |
| RN-07 | Send arm, rate, angle and recenter requests before, during and after a fault and reset | No enabled axes or nonzero drive demands. Observe zero forbidden writes from reset through shutdown. |
| RN-08 | In a disposable synthetic machine, deliberately write a monitored test register and separately feed the memory checker an over-budget map | Each negative control must trigger its exact expected failure. A missing monitor, unrelated failure or timeout fails the suite. |

Use a minimal read-only query fixture for RN-03 and RN-04 in task 6. Its payload
can be fixed if labeled as such. Full production routing remains in task 5.
Install independent bus monitors **before the first instruction**. Cover all
declared drive-enable, PWM, GPIO and DMA paths, including aliases. Fail on a
forbidden write even when its value is zero. Treat absent coverage as a failed
check. Report observed writes and address coverage separately from the firmware's
output mask. This establishes inhibition on the declared model only.

### Renode mechanical simulation

**Task 7 · requires tasks 3 and 6.** Use a separate, simulation-only
ELF with a synthetic actuator mailbox. Keep task 6 permanently inhibited. The
mailbox is the only destination for simulated torque. Keep all physical output
monitors active. Reject either ELF if its profile or protocol version disagrees
with the selected machine.

1. Start each run with a fixed seed, a recorded initial pose and a new reset
   epoch. At tick `k` publish a coherent section 7 sample and optional command
   before raising the timer interrupt. Use `now_us = k * 1000`.
2. Wait for one complete response containing schema version, epoch, tick,
   timestamp, enabled mask, drive kinds, SI demands and fault bits. Use the
   sequence number as the final commit field so partially written data is ignored.
3. Validate the response and advance the host plant exactly once to tick `k+1`.
   Apply zero torque on disabled axes. On missing, duplicate, stale, out-of-order
   or malformed data, freeze the plant, record the first failure and abort.
   Never reuse the previous demand.
4. Replay the exact recorded samples through the native controller independently
   of plant integration. Compare modes, faults, sequence and masks exactly.
   For the synthetic torque PID use an initial absolute tolerance of 0.000001 N·m.
   Reject non-finite outputs. Version any subsequent tolerance changes.

| ID | Required scenario | Pass condition |
| --- | --- | --- |
| RN-09 | Repeat a seeded run twice with the same ELF and inputs | Identical logical traces after removing host metadata. Native replay agrees at every tick within the declared tolerances. |
| RN-10 | Run the section 6 nominal disturbance and both additional loads for every axis, then expire a rate lease | Meet the section 6 tracking bounds. Stop integrating on expiry and inhibit on the first expired lease tick. |
| RN-11 | Corrupt each exchange condition in step 3 independently and reset mid-run | Detect the first bad exchange with no extra plant step. A new epoch rejects the previous response. |

#### Automation and evidence

Both entry points are planned. Run from the repository root.

```sh
make -f tools/dev.mk gimbal-mcu-renode-test
make -f tools/dev.mk gimbal-mcu-renode-plant-test
```

Record each task under the section 7 run directory. Include `report.json`,
`test.log`, Robot `output.xml`, the ELF and map, the platform inventory, UART
bytes with virtual timestamps, monitored writes and tick traces. Record hashes
of the ELF, fixtures and effective platform. On failure include the exact replay
command, first divergent tick and expected and observed values. Missing tools
or dependencies yield `blocked` and a nonzero exit. No fallback to host-only
tests. Physical execution time, actual stack headroom, electrical behavior and
recovery on real silicon stay explicitly unverified.

### Renode integration testing

**Task 8 · planned · mandatory release gate for the replacement MCU.** Tasks
4, 5 and 7 must pass for the same source and configuration. Run ArduPilot SITL,
the actual Linux `camera-app`, the compiled controller under Renode and the host
mechanical model together. Passing their separate suites is insufficient.
Run the section 1 browser and script checks against this stack as well.
Keep the existing camera-only release workflow unchanged.

The proposed target runs from the repository root.

```sh
make -f tools/dev.mk gimbal-mcu-renode-integration-test
```

#### Connections and routing

```text
ArduPilot SITL  <--- MAVLink 2 / external UART --->  MCU ELF in Renode
                                                       |           |
Linux camera-app  <---- A8 private UART bridge --------+           |
                                                                   |
SITL aircraft motion ---> host plant <---- simulation mailbox -----+
                           |                                       ^
                           +---- virtual IMU and encoders ---------+
```

- Put orchestration, byte forwarding and fault injection in
  `gimbal_mcu/sim/renode/integration/`. Keep independent scenarios and expected
  results in `gimbal_mcu/tests/integration/`. Reuse setup from the
  [ArduPilot harness](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/tests/run_ardupilot_mavlink_test.sh) and
  [camera SITL transport](https://github.com/fredgaffey/AP_CameraGimbal/blob/cf0f85058c62fcbb618ac54cbab94168f27821b8/sitl/README.md). Allocate isolated loopback ports,
  temporary camera settings and media per run. Tear down only owned processes.
- Route ArduPilot's gimbal and camera traffic through the simulated external
  UART at 115200 8N1. Connect the private UART at 230400 8N1 through a loopback
  byte bridge to `CAMERA_APP_UART=udp://127.0.0.1:<port>`. Preserve ordering,
  rate limits and fragmentation. The bridge may frame bytes for transport.
  It must never synthesize protocol replies, state estimates or motor demands.
- Select the task 7 simulation ELF with the real task 5 protocol handlers.
  Disable the stock gimbal responder and fixed task 6 query fixture. Remove
  direct camera-to-autopilot network shortcuts for serial routing tests. Enable
  direct aircraft-state input only once, as specified in section 5.
- Feed vehicle motion into the plant as a disturbance. Send only simulated
  sensor readings and normal protocol messages into the MCU. Derive the expected
  optical axis from independent vehicle and plant truth. Keep the selected
  simulated drive as the sole source of plant torque. Preserve task 6 bus monitors.

#### Clock and proof of execution

Pace live runs at 1× initially. Record the mapping between SITL time, Renode
virtual time, plant tick and the Linux monotonic clock. At each 1 ms control
tick, deliver inputs due by that timestamp, run one complete MCU exchange,
then advance the plant once. Reject missing ticks, time reversal and stale
epochs. Require a declared maximum clock skew per fixture and report the
observed maximum. Block accelerated runs unless all timeout sources share
the accelerated timeline. Use virtual time for flight metrics and a separate
host watchdog for deadlocks. Reproduce failing inputs via task 7 replay.

Record the loaded ELF hash, compiled profile, MCU boot epoch and tick count.
Correlate a seeded command across both ends of the relevant UART, the firmware
handler and the observed plant or camera effect. Before the scored scenarios,
pause the emulated CPU, drain pending bytes and issue a fresh query. A reply
while paused fails the gate. Resume, discard stale traffic and verify a new
query succeeds. Require this negative control for every tested profile.

#### Release scenarios

These are initial synthetic test targets. Freeze scenario inputs and thresholds
before running candidates. Use separate fixtures for upright and inverted A8
mounts. Keep requested poses inside travel limits except in explicit limit tests.

| ID | Exercise | Required result |
| --- | --- | --- |
| RI-01 | Discover both components on cold start and reconnect | Within 10 s of valid heartbeats see one gimbal and one camera with distinct IDs, correct capabilities and no duplicate responses. |
| RI-02 | Hold earth lock while each base axis oscillates ±5° at 0.5 Hz | After 2 s settling, measure 20 s of optical-axis error. RMS ≤1°, peak ≤3°. Apply the same bounds to horizon roll error. |
| RI-03 | Fly a 60 s circle with the aircraft nose toward the ROI and pitch within travel | After the first 2 s, 95th percentile pointing error ≤2° with no frame reversal. Derive the reference from vehicle and ROI positions. |
| RI-04 | Drive pilot angle, rate, stop, recenter and takeover through ArduPilot | Both signs and mounting transforms agree with section 5. Stop integrating at expiry, respect limits and reject competing commands. |
| RI-05 | Replay baseline and offline-tuned gains on nominal, 125% and 90% inertia | Meet section 6 bounds on each axis and retain baseline on regression. Verify the firmware gain hash. No live optimization. |
| RI-06 | Zoom, capture once and start and stop recording during motion | Verify zoom state, one still and a decodable recording. No duplicate actions or missed MCU ticks. |
| RI-07 | Independently drop or corrupt external MAVLink and private UART traffic, including both stop packets | Enforce the affected source's lease on the first expired tick. Reject corrupt frames. Reconnect without replaying stale motion. |
| RI-08 | Reset the MCU during rate control | Observe a new epoch, cleared demands, inhibited outputs and rediscovery. No drive until a new explicit arm and fresh command. |
| RI-09 | Restart Linux during MCU stabilization with a healthy direct control lease | Hold RI-02 bounds throughout the restart. Rediscover the camera within 10 s of readiness without restarting the MCU. |
| RI-10 | Repeat shared scenarios on two distinct declared simulated MCU configurations | Run at least two separate ELF builds with different processor budgets. Verify equivalent supported behavior and explicit rejection of unavailable features. A host-only profile cannot satisfy this check. |
| RI-11 | Run the previous accepted firmware and candidate against identical inputs | Compare tracking RMS, settling time, missed ticks, memory and fault behavior. Fail new faults, missed deadlines, budget violations or more than 5% degradation in tracking RMS or settling time. |
| RI-12 | Run a seeded hour of simulated flight with repeated mode changes and link interruptions | Zero unplanned resets, unaccounted ticks, forbidden writes or queue overflows. Bounded memory and successful recovery after every scheduled interruption. |

For RI-10, start with the same A8 mechanism and two CPU/memory configurations so
axis differences cannot mask a regression. Declare the second profile and build
it before claiming portability. For RI-11, pin an accepted reference ELF and its
provenance. For the first release require a reviewed, frozen reference build
before scoring the candidate. Never use the candidate as its own reference.
Record absolute tolerances for near-zero reference metrics before comparison.

#### Gate result and artifacts

Require all twelve checks and the execution negative control. A missing
dependency, absent reference, unimplemented second profile or skipped scenario
is `blocked`. An observed violation is `fail`. Both return nonzero. A smoke
subset can aid development but cannot satisfy the release gate.

Alongside the section 7 report save a scenario matrix, process versions, seeds,
configuration and artifact hashes, MAVLink log, raw bidirectional UART captures,
fault schedule, tick trace and camera evidence. Generate plots of target versus
measured orientation, pointing error, actuator saturation and clock skew.
Each failure must identify the first divergent timestamp, relevant frame or
tick, expected and observed outcome and a replay command. A simulation pass
still leaves the physical checks in section 8 outstanding.

## 7. Test evidence and AI development

Write a failing test for each new behavior, implement the smallest complete
change and rerun affected dependencies. Preserve unrelated work. Record a
minimal reproducer if blocked and continue independent tasks. Use stable
check IDs, deterministic clocks, fixed seeds and independent expected values.
Never regenerate expected values from a failing implementation to make it pass.

Run strict compiler warnings, host address and undefined behavior sanitizers
and a separate optimized build. Exercise invalid samples, saturation, reversal,
clock wrap, missing sensors and state transitions. Include negative controls.
A missing prerequisite, skipped required scenario or zero collected tests
must return nonzero. Keep performed checks distinct from planned checks.

### Evidence contract

Put each run in `build/gimbal_mcu/<run_id>/<task_id>/`. Preserve `report.json`,
`test.log` and relevant traces or link maps. Include these fields in every report.

| Field | Required content |
| --- | --- |
| `schema_version`, `task_id`, `result` | Integer 1, plan ID, and `pass`, `fail` or `blocked` |
| `source`, `argv`, `tools` | Revision plus content hash of relevant files including local edits and untracked sources, exact command and tool versions |
| `backend`, `profile`, `algorithm`, `seed` | Actual selected implementation, configuration hash, algorithm version and deterministic seed when applicable |
| `checks` | Requirement IDs, test names, status, expected values, tolerances, observations and artifact paths |
| `resources` | Flash, RAM, stack and maximum tick with units, limits and provenance when applicable. Label synthetic estimates and unknowns. |
| `first_failure`, `replay_argv` | First offending tick or case, expected and observed fields, and exact reproduction command. Use null when inapplicable. |

Use newline-delimited JSON with a versioned header and one record per tick.
Include the initial state, exact profile, sample ages, commands, faults and
injected disturbances necessary to reproduce each run. This minimal example
describes the inhibited first tick of a fresh instance.

```json
{"schema_version":1,"profile":"sim_a8","algorithm":"pid_min","seed":17,"initial_state":"BOOT","axis_order":["roll","pitch","yaw"]}
{"tick":0,"now_us":1000,"sample":{"time_us":1000,"valid_axes":7,"angle_rad":[0,0,0],"rate_rads":[0,0,0]},"command":null,"disturbance_nm":[0,0,0],"expected":{"enabled_axes":0},"observed":{"enabled_axes":0}}
```

`command: null` denotes no new command. A replay keeps any unexpired prior lease.
Represent invalid floats with explicit tags or captured wire bytes. Compare
integer fields exactly, compare numerical fields using versioned tolerances
across builds and compare logical fields without comparing object padding. Replay
must reproduce a recorded failure before a fix. Keep a minimal regression case
after the fix and retain the original trace for diagnosis.

## 8. microSD installation and release

The owner chose microSD as the primary install method on 2027-01-02. It replaces
the earlier USB-only requirement. Installing the camera application over USB is optional.

**One card cannot install both processors on a stock A8.** The card installs the
camera application. The gimbal MCU needs one USB step.

### Why the card cannot reach the gimbal MCU

`gimbal-mcu-sd-test` runs the original loader 0.2.1 and stock application 0.4.9
in Unicorn. The camera link is UART5 at 230400 8N1.

| Question | Result |
| --- | --- |
| Loader serial ports | With update requests waiting in all seven USART receive registers, it read none. It never accessed a USART or DMA register, left the UART5 clock and its pin clocks off, and enabled only interrupt 19, which is USB. |
| Same request over USB | Accepted at once. |
| Stock application, request on UART5 | Ignored for all 256 source addresses. An ordinary camera command on the same path reached its handler. |
| Stock application, request over USB | Cleared the ready word and reset into the loader. |

**The replacement application must refuse an update request from UART5.** The
loader cannot be served from the camera, so the request would leave the gimbal
in the loader until someone connects USB. Accept it over USB only, with motors
disarmed.

The boot guard has the same limit. After repeated failed starts it returns to
the loader, and recovery from there needs USB. The camera cannot do it.

An updater inside the replacement application could take later images over
UART5 after the first USB install. It is not designed, built or tested.

### Install order

1. **Check the package on the computer.** Verify both images against the
   SHA-256 values in the manifest. Check the board identity, both current
   versions and the whole MCU image before changing either processor.
2. **Camera from microSD.** Copy `SIYI_4K_MINI_UpgradeSD.bin` to the card and
   restart, as in `packaging/a8/README.md`. The camera application already
   supports stock gimbal firmware 0.4.9, so this state is usable.
3. **Gimbal MCU over USB.** Disarm, connect USB with external power on, send the
   image, restart and read back the running version.

To restore the vendor pair, reverse the order: the gimbal MCU first, then the
camera. Keep the vendor MCU image with the package. The factory loader has no
command to read flash, so the installer cannot copy the old image off a stock unit.

| Interrupted at | State left | Recovery |
| --- | --- | --- |
| Before the camera write | Both processors unchanged | Restart the install |
| During the camera write | No camera application. Gimbal MCU unchanged | Repeat the microSD install |
| After the camera, before USB | New camera with stock gimbal firmware | Usable. Continue with USB |
| During the MCU transfer | Gimbal MCU stays in the loader and does not stabilize | Repeat the USB step |
| During the MCU commit | Loader, or the complete new image | Repeat the USB step if it is in the loader |
| New MCU image fails to start | Loader, if the boot guard runs | USB. If the guard never runs, SWD |

### Rules for the USB updater

* **Stack pointer** — The loader reads 16 bytes above the image's initial stack
  pointer. If that is outside RAM, every boot faults and only SWD recovers the
  unit. Reject values above 0x200107F0, the highest a vendor image uses.
* **Length** — The loader does not limit the number of blocks. An overlong
  transfer erased settings at 0x0807D800. The updater must bound the block count,
  block length and destination itself.
* **Saved pages** — 0x0807D800 to 0x0807F7FF must not change.
* **Ready page** — Other words in the page at 0x0807F800 survive a normal update.
  The boot guard must not count an older image's marks against a new one. A power
  cut during the commit can erase them.
* **Attempts** — Stop after three unanswered tries. Never repeat a rejected image.

* **Finished images** — The loader does not clear its ready word when a new transfer
  starts. Overwriting a finished image before the unit restarts can leave a broken
  image marked ready, and then only SWD recovers it. The updater must prove that the
  loader has just started before it sends the first block. The loader never reports
  its ready word. It answers an empty finish request (length 0, sum 0) only if a
  transfer was begun since it started, but a refused begin hides a finished one.
  So `a8_update.py` also demands that the same run saw the loader start.
* **Receive buffer** — 160 bytes without a start byte or a framing error block the
  loader's receiver until its power is cycled.
* **Identity** — The loader and stock firmware answer command 0x0A with the
  application version, loader version and a unit number. The loader reports version 0
  and the same unit number on every unit, so it cannot show which unit it is.

`gimbal_mcu/tools/a8_update.py` is the updater. Its serial code has run on pseudo-terminals only.
`make -f tools/dev.mk gimbal-mcu-bench-package` builds a first package with locked motors, and
[first-bench-test.md](../gimbal_mcu/docs/first-bench-test.md) says how to use it.
Owner steps are in [install.md](../gimbal_mcu/docs/install.md). To test it, run:

```sh
A8_MCU_IMAGE=/path/to/full-512KiB.bin A8_MCU_IMAGE_0412=/path/to/gimbal-v0.4.12.bin \
  make -f tools/dev.mk gimbal-mcu-updater-test
```

### Only hardware can confirm

* Whether the camera keeps power, and what its link does, while the MCU is in the
  loader. In simulation the loader leaves the UART5 pins unconfigured.
* The real USB transfer, including reconnection after each reset.
* Flash behavior on real power loss, and the physical RAM size.
* The replacement MCU image itself.

Run the checks with Unicorn 2 and the captured controller image, which is not in
this repository. The target exits nonzero while any item above is unproven.

```sh
A8_MCU_IMAGE=/path/to/full-512KiB.bin make -f tools/dev.mk gimbal-mcu-sd-test
```

### Task 9. Establish feasibility early

Read `packaging/a8/README.md` and the
[manufacturer's A8 documentation](https://www.siyi.biz/en/product/tri-axis-single-camera-gimbal/a8-mini/download/).
The existing package documents camera v0.3.7 and gimbal v0.4.9 as its starting
pair. Treat that as a candidate to investigate. Record support by board revision,
bootloader and starting software pair.

| ID | Required evidence |
| --- | --- |
| USB-01 | Identify the unit and both versions before writing. Record normal and update-mode USB identities, endpoint ownership and reconnect behavior. Reject unknown revisions. |
| USB-02 | Establish a supported route to each destination, microSD for the camera and USB for the gimbal MCU, accepted image format, size limits, verification and install order. Explain how the first camera image reaches stock Linux without a preinstalled project agent. |
| USB-03 | Identify a recovery path after each partial update, including either application failing to start. Mark assumptions and capture references separately. |

Use documentation and sanitized fixtures first. An emulator can test the
protocol assumptions. Physical claims require matching board evidence. Leave
the release blocked if either path remains unverified. Continue simulation,
development and package tests against clearly labeled fixtures.

### Task 10. Production port and paired package

Implement a board-specific production target after independently verifying
the MCU, pin map, clocks, memory regions, calibration storage, feedback,
commutation, drive inhibit polarity, power limits and watchdog. Record the
controller revision shared with task 8, every build difference and production
memory map. Reject diagnostic and simulation images in the installer.

Deliver a single versioned archive containing the matched Linux application
and MCU images, manifest with board IDs and permitted starting pairs, versions,
sizes and hashes, compatible installer, license notices, installation instructions
and recovery instructions. Preserve vendor-required verification mechanisms.
Keep original code under the project license. Document retained components and
their terms in `THIRD_PARTY.md`. Include third-party files only with verified
redistribution rights. Keep device credentials and calibration out of releases.

The installer must validate **both** images and compatibility before changing
either processor. Preserve settings and calibration. Inhibit drives, update in
the verified order, reconnect to the same unit across resets and verify each
running image. Track progress per release and device. After interruption, check
actual state before resuming. Keep incomplete or incompatible pairs inhibited.
Return a clear per-processor result and recovery action.

| ID | Offline acceptance |
| --- | --- |
| USB-04 | Wrong board, corrupt or truncated payload, mixed versions, unknown base, insufficient space or missing recovery route stops installation before the first write. |
| USB-05 | Simulate disconnection, host restart and power loss at each persistent transition. Resume or recover without selecting another device. |
| USB-06 | Test first install, repeat install, upgrade and restore. Inject a wrong running version or failed health check. Prevent false success and preserve calibration. |

### Task 11. Physical acceptance and builder handoff

Use a separately authorized bench procedure and a recoverable test unit.
Confirm inhibition, electrical limits, timing, stack headroom and watchdog
behavior before powered movement. Record board revision, anonymized unit ID,
source revision, package hashes, starting and ending versions and test logs.

| ID | Mandatory evidence |
| --- | --- |
| USB-07 | Install on a supported stock unit, the camera from microSD and then the gimbal MCU over USB. Disconnect USB, cold boot and independently confirm both project build IDs. |
| USB-08 | Demonstrate camera functions and concurrent gimbal stabilization through ArduPilot. Verify angle and rate control, safe stop, settings persistence and matching browser and script readback. |
| USB-09 | Upgrade to a second compatible pair and restore the previous pair by the same route. Verify both builds and calibration after each reboot. Demonstrate interruption recovery on the test unit. Record whether recovery is automatic or requires the host. |

**Return to the owner** the source revision, reproducible build commands,
matched installer and images, supported-device matrix, test reports, known
limitations and recovery instructions. State which checks passed, failed or
remain blocked. If no installable pair is verified, return the working source
and evidence with the specific blocker. Never label a simulated or partial
installation as a completed release.
