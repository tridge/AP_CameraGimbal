# Portable gimbal controller for AP_CameraGimbal

**Implementation specification · draft 2 · first target SIYI A8 Mini**

Build one portable **GNU C++17** controller inside [gimbal_mcu/](../gimbal_mcu/README.md).
Run the same controller against a deterministic mechanical model, a microcontroller
simulator and eventually a physical board. Keep the existing Linux camera application
and its public interfaces working with both stock and replacement controllers.

The [machine-readable plan](gimbal-mcu-plan.json) lists dependencies, file scopes,
test commands and acceptance criteria. Start with the [AI handoff](#7-ai-handoff-and-test-evidence).
Only the baseline is implemented. All profiles and new targets below are proposals.

**First build goal** — a simulated A8 accepts a command through the existing camera
protocol, moves three simulated joints, reports measured attitude, stops on stale
input, and can replay the run deterministically. A second, deliberately different
virtual board must build from the same core. No motor or flash access is needed.

## Build order for tonight

Start in the AP_CameraGimbal root. Each row should be independently reviewable.
Resolve failures before advancing to dependent work. Aim for rows 0–3 tonight.
Rows 4–6 can proceed independently after their listed dependencies pass.

| Order | Deliverable | Done when |
| --- | --- | --- |
| 0 | Establish the baseline | Run the six existing controller tests below. Record the repo revision, local changes, compiler and test output. |
| 1 | Portable controller and clock | A C++ test supplies timestamped samples and commands. A disarmed or faulted tick has an empty output mask. Replaying identical input twice produces identical output on the same build. |
| 2 | Two virtual board profiles | Three-axis torque and two-axis position profiles share the core. Run a reduced build and a full build. Fail incompatible configurations and deliberate budget overruns. |
| 3 | Closed-loop A8 simulation | The existing Python protocol adapter drives the C++ controller. Exercise angle, rate, stop, recenter, stale data and fault recovery in both mounting orientations. |
| 4 | Offline autotune and replay | Produce a per-axis comparison against baseline. Reject regressions and preserve the last accepted gains. |
| 5 | Linux and ArduPilot integration | Run the real camera service with the simulated MCU. Verify routing, discovery, frame conventions and disconnects in ArduPilot SITL. |
| 6 | Cortex-M4 diagnostics build | Cross-compile the same core, inspect the link map and run a motor-inhibited image in Renode. Keep it outside camera release packages. |

### Commands that exist today

```sh
# Host C compiler, Python 3 and Make. No camera or Arm toolchain required.
make -f tools/dev.mk gimbal-mcu-test

# Optional cross-compile smoke check. This produces an object only.
mkdir -p build/gimbal_mcu
arm-none-eabi-gcc -std=c11 -O2 -Wall -Wextra -Werror -ffreestanding \
    -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
    -c gimbal_mcu/axis_pid.c -o build/gimbal_mcu/axis_pid.o

# Existing integration suites, after installing their own dependencies.
make -C camera_app mcu-uart-test
make sitl-test CAMERA=a8
make -f tools/dev.mk ardupilot-mavlink-test
```

The first command exercises the [C axis PID](../gimbal_mcu/axis_pid.c) and
[Python mechanical model](../gimbal_mcu/simulation.py). The integration suites
currently exercise their existing simulators. Passing those suites alone gives no
coverage of a replacement MCU. Add an explicit controller selection and record the
actual backend in each integration test report. See [SITL setup](../sitl/README.md).

## 1. Ownership and boundaries

| Component | Owns | Boundary |
| --- | --- | --- |
| ArduPilot | Gimbal manager, pilot and mission requests, aircraft attitude | MAVLink Gimbal Device v2 and Camera v2 |
| Linux camera service | Camera component, imaging, recording, zoom, network routes, web controls and logs | Existing camera backends and private MCU link |
| Gimbal MCU | External serial port, serial gimbal device, command arbitration, sensing, stabilization, drive inhibit and faults | Board drivers below, normalized commands above |
| Simulation | Clock, mechanical response, simulated sensors, link interruption and replay | Same C++ controller inputs and outputs as the board |

The MCU must keep its control deadline when Linux is absent, restarting or busy.
On the A8 serial route, Linux must not publish a second gimbal device or execute
a gimbal command already consumed by the MCU. Preserve the existing Linux network
route. If serial and network clients can both reach the same axis, the MCU arbitrates
them before motion. One command must produce one state transition.

### Proposed layout

Keep the current PID API available while moving code into these areas incrementally.
Create files as needed. Follow section 8 for vendor files and provenance.

| Path under `gimbal_mcu/` | Contents |
| --- | --- |
| `core/` | Controller state, estimator interface, modes, trajectory limiting, PID and fault logic |
| `hal/` | Clock, sensor acquisition, drive, transport and persistent storage contracts |
| `drivers/` | Reusable device drivers, with injected bus and clock operations |
| `boards/<name>/` | Hardware selection, pin mapping, bus configuration, startup, linker layout and timing budgets |
| `protocols/` | MAVLink device, SIYI SDK and A8 private framing adapters |
| `sim/` | Synthetic sensors, deterministic clock, mechanical model and replay adapters |
| `tests/` | C++ tests, protocol fixtures, reference traces, integration and regression tests |

Start with compile-time C++ board descriptors. Add a generator only when multiple
boards justify one. Keep Linux, Python, RTOS, vendor SDK and MCU register headers
outside the portable core. Only board glue selects implementations. A new board
using existing peripherals should require no edits to the controller or protocols.

## 2. C++ interface and timing

### Language and units

Use **GNU C++17** for the new portable core, drivers, HAL and native tests.
Match the [camera project's compiler policy](cpp-refactor.md) with
`-std=gnu++17 -fno-exceptions -fno-rtti`. This is the camera project's language
choice. Follow the [ArduPilot style guide](https://ardupilot.org/dev/docs/style-guide.html)
for naming and units. Use four spaces, lower-case names with underscores for
variables and functions, capitalized class names with underscores, and scoped
PascalCase enums with uppercase entries and trailing commas. Keep the MCU core
free of heap allocation and C++ standard library dependencies.

Retain the tested [C11 PID](../gimbal_mcu/axis_pid.c) as the numerical baseline.
Compile it with the C compiler and expose its header through an `extern "C"`
wrapper in the C++ adapter. Keep vendor C drivers in C. Expose a thin C ABI to
Python for host simulation with explicit field conversion. Keep C++ class layout
private. Maintain one active PID implementation. Require differential tests
against the baseline before replacing it.

Use SI units internally and **roll, pitch, yaw** axis order. Apply the same names
in the C++ API, replay fixtures and reports. Place the frame before the unit
when a field has a fixed reference frame. For a selectable frame, carry the
frame enum alongside the values. Suffix single-value getters as well.

| Quantity | Examples | Meaning |
| --- | --- | --- |
| Angle | `angle_rad`, `get_yaw_rad()` | Radians |
| Angular velocity | `rate_rads`, `gyro_body_rads` | Radians per second |
| Angular acceleration | `accel_radss` | Radians per second squared |
| Clock and interval | `now_us`, `timeout_ms`, `dt_s` | Microseconds, milliseconds, seconds |
| Sample frequency | `sample_hz` | Hertz |
| Degree-based boundaries | `pitch_deg`, `rate_degs`, `angle_cd` | Degrees, degrees per second, hundredths of a degree |
| Mechanical torque | `torque_nm`, `disturbance_nm` | Newton metres. The project defines this suffix locally. |

Convert at each protocol or sensor boundary exactly once. Keep calibration
separate from wire transforms. Use scalar-first MAVLink quaternions. SIYI
angle counts are **tenths** of a degree for the fields described in section 5.
Keep them in a signed integer such as `pitch_raw` until conversion. Test that
900 counts yield 90° and π/2 rad before axis transforms or travel limits.
Check both signs, round trips to the nearest count, and 1000 µs → 0.001 s.
A rate of π rad/s over that interval must advance an unconstrained target by
0.00314159 rad within 1e-7 rad. These tests catch scale errors that a closed-loop
test can hide if both ends share the same conversion bug.

### Controller API

This declaration sketches the in-memory API for milestone 1. Each caller owns a
controller instance with its own integrator, estimator and fault state. Initialize
all state explicitly and keep the wire format separate.

```cpp
#include <stdint.h>

namespace Gimbal {

constexpr uint8_t AXIS_COUNT = 3;

enum class Axis : uint8_t {
    ROLL,
    PITCH,
    YAW,
};

enum class Drive : uint8_t {
    ABSENT,
    TORQUE,
    VELOCITY,
    POSITION,
};

enum class Mode : uint8_t {
    INHIBIT,
    HOLD,
    ANGLE,
    RATE,
    CENTER,
};

enum class Frame : uint8_t {
    VEHICLE,
    EARTH,
};

struct Sample {
    uint64_t time_us{};
    uint8_t valid_axes{};
    float angle_rad[AXIS_COUNT]{};
    float rate_rads[AXIS_COUNT]{};
};

struct Command {
    uint64_t received_us{};
    uint64_t expires_us{};
    Mode mode{Mode::INHIBIT};
    Frame frame{Frame::VEHICLE};
    uint8_t axes{};
    float angle_rad[AXIS_COUNT]{};
    float rate_rads[AXIS_COUNT]{};
};

struct Axis_Output {
    Drive kind{Drive::ABSENT};
    float torque_nm{};
    float rate_rads{};
    float angle_rad{};
};

struct Output {
    uint8_t enabled_axes{};
    Axis_Output axis[AXIS_COUNT]{};
    uint32_t faults{};
};

struct Config;

class Controller {
public:
    bool init(const Config &config);
    bool arm();
    bool clear_fault();
    void disarm();
    bool step(uint64_t now_us, const Sample &sample,
              const Command *command, Output &output);
};

} // namespace Gimbal
```

Define the configuration and private controller state during implementation.
A null command pointer means no new command. Read only the output field named by
the drive kind and clear the other fields on every tick. A command must never
implicitly arm a drive. For the first milestone use joint-space vehicle commands.
Add timestamped vehicle attitude and an estimator validity flag before accepting
earth-frame commands. Return an unsupported status until those inputs exist.

**Tick contract**

1. Start every tick with a fully initialized, inhibited output. Snapshot the latest
   complete sensor sample and selected command. Keep asynchronous parsing outside the tick.
2. Reject invalid timestamps, expired commands, missing required axes, non-finite
   active fields and stale estimates. Check ordering before subtracting unsigned times.
   Establish the time origin on the first tick with outputs inhibited.
3. Compute elapsed seconds from successive ticks. Enforce the profile's minimum and
   maximum interval. Never integrate a large time jump after a pause or reboot.
4. Resolve the target, apply travel, speed and acceleration limits, then step each
   supported controller. Clamp limited yaw joints physically. Wrap only continuous axes.
5. Publish a coherent output only after every enabled axis succeeds. Any failing axis
   clears the entire output mask. The HAL must inhibit disabled channels explicitly.
   Zero position is a valid command and cannot represent drive disable.
6. Record timing, saturation, fault and dropped-message counters outside the critical
   path. No blocking I/O, persistent writes, heap allocation or logging inside the tick.

Start the host model at its existing 1 ms step. Test several time steps and injected
jitter. Hardware rates, maximum sample age, command deadlines and watchdog budgets
must come from each board's measurements. Keep them separate from telemetry rates.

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
| `siyi_a8_diag` | N32G4FR startup, timestamps, read-only diagnostics | Permanently inhibited |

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
| CHECKS | Validate profile, calibration, timing and samples. Enter READY or FAULT. | Inhibited |
| READY | Accept diagnostics and explicit arm with fresh inputs. Latch the current pose before enabling control. | Inhibited |
| ACTIVE | Hold, angle, rate or recenter. On disarm clear all setpoints and integrators. | Only validated axes |
| FAULT | Record cause and inhibit. Require an explicit clear, repeat CHECKS, then require a new arm. | Inhibited |
| UPDATE_PENDING | Enter only after disarm, discard motion requests and preserve diagnostics if update entry fails. | Inhibited |

An expired rate command must stop integrating immediately. On an expired control
lease, inhibit and require rearming. Link recovery must never replay a queued motion
request. On healthy mode changes seed the new trajectory from the measured pose.
Disarm and fault handling outrank every control source. Use a single active source
lease with explicit takeover, source identity and a local expiry. Reject competing
motion requests while the lease is active. Keep camera operations independent.

## 5. Linux and ArduPilot compatibility

### Source inventory

The checkout inspected was `67099f9`. The requested “MK11” is assumed to mean
**SIYI MT11**. The following references are pinned for reproducibility. They
describe camera-side behavior. No standalone MT11 motor controller was located
in the fork's master or `pr-gimbal-mount` trees inspected.

| Reference | Reuse or test |
| --- | --- |
| [Tridge’s pr-gimbal-mount](https://github.com/tridge/AP_CameraGimbal/blob/cc743af99e30ffe43b0ca381a6b4857ff7d6f185/camera_app/src/backends/mt11/control.cpp#L413-L438) and [stop behavior](https://github.com/tridge/AP_CameraGimbal/blob/cc743af99e30ffe43b0ca381a6b4857ff7d6f185/camera_app/README.md#L355-L371) | Native rate commands and release on loss of control |
| [pr-gimbal-encoders](https://github.com/tridge/AP_CameraGimbal/blob/1f2311ad7b0f99409943603c33aa70ef3b7371af/camera_app/README.md) | Raw joint samples, subscription ownership and GENC logging |
| [pr-gimbal-vehicle-state](https://github.com/tridge/AP_CameraGimbal/blob/3b3cfc0bf4d710203f6f386775e25cf5d17066d0/camera_app/README.md#L282-L302) | Vehicle state forwarding, age limits and direct-link selection |
| [Upstream snapshot](https://github.com/ArduPilot/AP_CameraGimbal/blob/76069f92609cf415f3aca6bf805ab5ba61f4ac32/camera_app/README.md) | Already documents GENC and MAV_GMB_STATE. Check the chosen base before adding code. |

Keep fork-specific behavior in compatibility fixtures until verified on the chosen
base. Preserve the source revision with each fixture. No branch merge is implied.

### Private link and camera routing

Use the [Linux backends](../camera_app/src/backends/) and [current simulator](../sitl/gimbal_sim.py)
as compatibility references. Keep the protocol version independent of the control
profile. The following are settings for fixtures, never instructions to open ports.

| Property | [A8](../include/apcam/target_a8.h) | [MT11](../include/apcam/target_mt11.h) |
| --- | --- | --- |
| Private UART, 230400 8N1 | `/dev/ttyS1`, v2 | `/dev/ttyAMA3`, v3 |
| Linux → MCU IDs | `2C → 2E` | `34 → 2E` |
| Native rate command, hex | `6B/06` | `11/9A` in mount branch |
| Joint limits, degrees | Pitch −90…25, yaw −135…135 | Pitch −90…30, continuous yaw |

1. Replay A8 startup `6B/14`, `15`, `17`, telemetry request `6B/0D`,
   attitude `6B/50`, preset `6B/07` and SIYI tunnel `6B/16`.
   Exercise SDK `07` rate, `08` center, `0D` pose and `0E` absolute yaw then pitch
   in tenths of degrees. Validate both orientations against independent wire examples
   using the [shared transform definitions](../include/apcam/gimbal_transform.h).
2. Preserve the [serial routing contract](../camera_app/README.md). The MCU owns the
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

Keep [MechanicalA8](../gimbal_mcu/simulation.py) as a protocol and plant adapter.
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

Renode exercises compiled firmware, startup, timers, interrupt handling and UART
behavior. The host plant exercises mechanics. Connect them later through a
versioned fixed-step exchange with sequence numbers, sample time and demand kind.
Advance once per acknowledged tick. Reject duplicate, missing or out-of-order
steps. Explicitly label stubbed peripherals and uncovered hardware behavior.


## 7. AI handoff and test evidence

Use this prompt from the repository root in the working copy that contains
`gimbal_mcu/`. A clean clone needs those files and the Make target first.

> Read docs/gimbal-mcu.md and docs/gimbal-mcu-plan.json. Work offline on the
> first task whose dependencies have passed and whose acceptance checks remain
> incomplete. Start by running task 0. Use GNU C++17 for new firmware and follow
> section 2 for ArduPilot naming, units and conversion tests. Keep the C11 PID
> baseline. Preserve unrelated edits. For each planned task write a failing test, implement the smallest complete behavior, run the task
> and its dependencies, and record evidence. Continue until task 3 passes before
> attempting optional work. Leave time to rerun the baseline and summarize the
> last passing task, failures and next command. Do not access hardware, package
> releases, publish changes, or change acceptance thresholds to get a green run.

### Execution rules

- Read the plan as data. Each `argv` runs from the repo root. A planned target
  must be implemented with its tests. Its name alone confers no coverage.
  `paths` and the shared paths give the intended edit scope. Coordinate changes
  to shared interfaces and keep one owner for each shared file.
- Budget the first 10% of the night for baseline and fixtures, 40% for the
  controller and profiles, 30% for closed-loop tests and 20% for verification
  and handoff. Defer optional work if the core takes longer. Stop a failing
  task after two unsuccessful repair attempts, capture the smallest reproducer
  and continue only with independent work.
- Each requirement gets a stable ID such as `GM-01-LEASE`. Include it in the
  corresponding test and report. Check expected results against hand-calculated
  vectors, analytical models or independent captures. Never regenerate expected
  outputs from the implementation under test to resolve a failure.
- Keep a fast host suite independent of cameras, network, root privileges,
  wall-clock sleeps and Arm tools. Run strict warnings on GNU C++17 and the C11 baseline,
  address and undefined behavior sanitizers in native host tests, and a separate optimized build. Test two
  controller instances interleaved to detect shared state. Check finite outputs,
  saturation, time reversal, timestamp wrap in the HAL and all state transitions.
- For each target run at least one negative test that demonstrates the gate
  detects its intended failure. A missing dependency, zero collected tests or
  skipped mandatory scenario cannot pass. Emit a nonzero exit on failure or
  blockage. Keep task results separate from the static plan.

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

## 8. Release boundaries

The overnight deliverable is host simulation and evidence. Keep existing camera
packages and default SITL behavior unchanged. Publish the original controller, tests, simulator
and documentation under the project license. Follow [the third-party inventory](../THIRD_PARTY.md)
and keep third-party components under their own terms.

For vendor firmware, publish the model, board revision, version, official source,
file size and SHA-256 when verified. Include the vendor binary publicly when the
applicable redistribution rights are documented and any notice or source obligations
are met. Record the basis per artifact. Otherwise link to the
[official A8 download](https://www.siyi.biz/en/product/tri-axis-single-camera-gimbal/a8-mini/download/)
and allow a local, hash-checked input. Reference the [A8 packaging notes](../packaging/a8/platform/README.md)
and [MT11 base image notes](../packaging/mt11/base/README.md). Treat a device dump
as a separate artifact. Check for credentials, identifiers and unit-specific
calibration before sharing anything derived from it. The host suite must run
without a vendor download.

Before enabling hardware, independently verify the board revision, pin map, drive
inhibit polarity, sensors, scaling, electrical limits, timing and watchdog response.
Require an independently reviewed bench procedure and a tested recovery path.
Track firmware installation, interrupted update recovery and automatic rollback
as separate qualifications. A successful host restore or emulator run does not
demonstrate autonomous rollback on the physical device.
