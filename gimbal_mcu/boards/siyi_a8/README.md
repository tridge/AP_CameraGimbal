# SIYI A8 Mini V3 board port

The application image for the gimbal MCU (Nations N32G4FR), behind the factory loader.
It has only run offline, in an emulator. **Do not flash it yet**: see the open points below.

```sh
make -f tools/dev.mk gimbal-mcu-port        # build/siyi_a8/locked/app.bin
make -f tools/dev.mk gimbal-mcu-port-test   # all offline tests, in parallel; a blocked test is not a pass
make -f tools/dev.mk gimbal-mcu-port-bench-motors  # bench only, build/siyi_a8/bench-motors
make -f tools/dev.mk gimbal-mcu-usbdev-test # USB, against the original loader and stock applications
make -f tools/dev.mk gimbal-mcu-bench-package # the motors-locked package, in build/a8-mcu-bench
make -f tools/dev.mk gimbal-mcu-bench-test  # that package, with the owner's tools
```

Register values cite fact IDs such as `[heater.output]` from the evidence files
`claude-board/board.json` and `claude-motor/motor.json` in the gimble repository.

## Builds

| Build | Motors | Loader marker |
| --- | --- | --- |
| Default | Locked. No motor code is linked, no timer is touched and the motor pins stay released | Valid |
| `SIYI_A8_MOTOR_UNLOCK=1` | Bench only, behind a runtime gate that a debugger must open | Invalid, so the loader refuses it |
| `SIYI_A8_FLIGHT_RULES=1` | With the unlock: the flight rules of `rules.h`. The bench rules are the default | Invalid |
| `SIYI_A8_HEATER=1` | No change. Turns on the IMU heater, whose gains are unmeasured. Off by default | Valid |
| `SIYI_A8_USB_LOADER_ENTRY=0` | No change. Leaves the USB driver out. It is in by default | Valid |
| `SIYI_A8_TEST_UPDATE_ENTRY=1` | Emulator tests only | Invalid |

With `SIYI_A8_OFF_DRIVES_PA9_LOW=1` the bench build also lowers PA9 when motors go off. It is off by
default because the polarity of PA9 is unverified. The normal off state is compare 600 of
1200, 50 percent, on all nine phases. The three phases of a motor are then always at the same level, so
no winding sees a voltage and a moving motor brakes. Stock starts its timers at compare 36 on all nine,
which is the same zero vector with another duty. Ours is deliberate: one off value from boot to reset.

## How a sensor reading becomes a motor voltage

| Priority | Runs | Does |
| --- | --- | --- |
| `0x00` | Tick, 4 kHz | Asks for a sensor round, counts lost frames, watches for stalls. Held back only for the nine writes of a motor update or stop |
| `0x40` | Sensor interrupt | Reads IMU and encoders. Then `motor_tick()` turns the newest complete demand into nine compares |
| `0x80` | Control, every frame | `control.cpp`: disarm, arming, the core's `Pointing`, new demand, status |
| `0xC0` | USB | |
| none | Main loop | `integration.cpp`: both serial links, settings, ADC, heater, watchdog |

Stock also reads, controls and drives at 4 kHz. Neither firmware has a 10 kHz motor tick.

* **Control may be late.** Motors keep following the rotor with the last demand. A frame that arrives
  while control is busy is skipped and counted. That shows as degraded for a second. When control has
  finished nothing for too long the motors go off, and later the board resets. The limits are in the table
  of bench and flight rules below.
* **Shared records** are copied whole while their most urgent user is held back. The case
  `path-shared-data` checks this on every access.
* **A damaged sensor round gives no frame.** Encoder replies have no parity or status that the evidence
  shows, so a round starts with an empty receiver, counts its bytes and ends with the IMU identity.
* **Disarm** turns the motors off at once in the main loop and is passed to control, which obeys before
  its next step. Nothing received later overtakes it.
* **Timing budget.** In the worst case, when every fetch waits for flash, control may take 138 us and all
  interrupts of one 250 us tick together 203. `path-timing` fails if the estimate grows past either. It
  counts instructions, so measure it on the part. It now gives 126 and 185. If control does miss a tick,
  the overrun is counted, and a core that stays too slow turns the motors off.
* **The camera must answer first.** No link can move a motor until the camera has answered message `6B/64`
  since the last reset. An older camera build never does, so with it the motors stay off.

## Where the limits and gains come from

| Value | Setting | Source |
| --- | --- | --- |
| All gains, clamps and filters of the stabiliser | `core/stabiliser.cpp` | Stock |
| Gains of the trial of a suspicious motor: 13, 11, 15 V/rad and 0.7, 0.5, 0.9 V per rad/s | `board_gains` | Stock's joint angle loop, without its integral |
| Motor voltage limit 5 V, 9 V assumed supply | `board_profile`, `motor.cpp` | Stock `[max_vector]` |
| Speed 75 deg/s, acceleration 75 deg/s2 | `board_profile` | Stock `[angle_command]` |
| Travel: pitch -90 to 25, yaw -135 to 135 deg | `board_profile` | Stock `[angle.limits_normal]` |
| Travel: roll -23.7 to 23.7 deg | `board_profile` | Stock's assumed stop. The real stop is not measured |
| Signs, pole pairs, phase order, tick rate, IMU scales | `motor.cpp`, `control.cpp` | Stock |
| Joint neutrals, motor zeros, gyro and accelerometer corrections, heater set point | read at start | The real unit's own calibration pages |
| Highest speed 45 rad/s | `limits.h` | Stock's highest rate demand. Stock has no overspeed stop |
| First motion 2 V, held joint 2 V, for at most 60 s | `limits.h` | Stock's output in its start and stall states |
| Time at 2 V or more: 174 s with flight rules | `limits.h` | Stock, 173.97 s from rest |
| The same on a bench: 87 s | `limits.h`, `SUSTAINED_SHARE` | **Ours**: half of stock's time, for the first tests |
| Current reading of 2823 raw in a third of 30 s: every axis down to 2 V, motors stay on | `motor.cpp` | Stock `[current_monitor]`. Its value in amperes is unknown |
| No action at a low supply | `motor.cpp` | Stock, which only flags 10 V or less |
| Motors off for opposed, stalled, lagging or contradicting motion, and the trial length | `board_profile` | **Ours**: wrong wiring, a stuck joint or a damaged sensor. Stock has no such check |
| Motors off 3 deg beyond travel | `board_profile` | **Ours** |
| Motors off without calibration, without control for some ticks, or after a firmware fault | `motor.cpp`, `control.cpp` | **Ours** |
| Motors off without supply and current readings for 0.2 s, bench only | `rules.h` | **Ours** |
| Lost frames and late control | `rules.h` | **Ours** |
| Heater gains | `heater_control` | Not measured. The heater is off by default |

The case `stock-limits` compares `limits.h` and both profiles with the evidence file
`motor-hardware/limits.json` and allows one difference, the bench time. No value was tried on a real motor.

## Settings

Two flash pages, `0x0807C000` and `0x0807C800`, hold numbered records with a CRC. Saving only programs
blank words, and only with motors off and the controller at rest. Damaged or impossible records are ignored:
the older record counts, or else the built-in values. Motors stay off either way. Pages are erased at start alone, before
sensors and motors run. One start has room for 15 to 55 saves, after that saving fails until the next one.

## Boot guard

The factory loader starts the application whenever the ready word is set, even after a crash. The
guard runs first after reset and records each start in its own flash page, `0x0807D000`, the last of
the application window. Settings lie below it, so an image must end at or below `0x0807C000`. That limit is
`IMAGE_END` in `tools/a8_loader_protocol.py` and nowhere else. The linker, the firmware, the package maker
and the installer all use it, and the case `image-end` tries one byte more on each. Neither stock version
uses these pages, and neither an install nor a return to stock changes them.

* **Three crashes in a row** return the unit to the loader. A crash needs evidence: a fault record in
  RAM, or a watchdog reset. The loader clears the reset causes only after a watchdog reset.
* **Starts that merely ended**, by power loss or by a crash without evidence, are neutral up to a
  limit: 32 in a row once USB is proven, 8 before that.
* **USB is proven by a reply.** A computer must have taken the reply to one request since this image was
  installed. Register checks cannot show that, so a cable without a request is not enough. The healthy mark
  is the record of it in flash, under this build's identity. Without the record no start is ever marked
  healthy, so **every** start counts, however long, and the ninth ends in the loader. With it, the unit
  works without a cable, and a USB fault no longer counts against the image.
* **Healthy** means five seconds in which control, sensors and main loop all kept running. Armed
  motors are not needed, and serial, ADC and heater faults do not matter. It clears both counts.
* **The healthy mark needs a USB driver.** Only a build with `SIYI_A8_USB_LOADER_ENTRY=1` contains it,
  and that build does not link without the driver's `usb_loader_entry()`. Until USB is proven the driver
  must also have called `usb_entry_report()` within the last 0.1 s.
* **A start that cannot be recorded goes to the loader.** A mark word that refuses is passed over, and an
  erase writes the known count again. If even that fails, nothing could stop a crash from repeating.
  So a unit whose mark page is worn out always waits in its loader, and only stock firmware runs on it.
* **Recovery needs USB.** The loader does not listen on the serial links. `request_loader()` therefore
  refuses requests from them, and any request while motors run.
* **New image, new count.** Marks follow an identity word made from the linker's build ID.

### Why 32 and 8

A higher limit tolerates more short starts on a weak battery, but lets a crash that leaves no evidence
repeat more often. Such a crash needs RAM loss as well, because every fault path and the watchdog leave
evidence. 32 costs at most 32 manual power cycles in that rare case. One start that stays up for about
six seconds clears the count. Before USB is proven, the limit is the only way to install another image if
USB does not work, so it is small: eight starts cost a few minutes. The installer's own check supplies the
proof, so an owner who sees `SUCCESS` never meets this limit.

### Flash writes and power loss

Normal running never erases the loader's page, so a power cut cannot lose the ready word. The guard
erases its own page about once in 240 healthy starts: after the healthy mark, with motors off and a
fresh supply reading above 10 V. A cut there, within some milliseconds, loses the count and the USB proof.
The next reply over USB restores the proof. Without one the unit waits in its loader after eight starts. The loader's page is
erased only when entering the loader on purpose, and a cut there also ends in the loader.

### Before the start is recorded

The guard touches only its stack, three retained words, the reset flags, its own code and constants,
the ready word, the mark page and the flash controller. The test `guard-minimal` checks this from every
clock and reset state that the loader was seen to leave, and lists each load and store in
`build/siyi_a8/guard-risk.txt`. A fault there repeats without being counted, and only SWD recovers it.

## USB

The port appears as the same CDC serial device as stock (0483:5740) and accepts the stock "pc link"
frames. `usb.cpp` is the driver, `usb_requests.cpp` the requests.

| Request | Answer |
| --- | --- |
| `0x0A` identify | Application version, loader version read from flash (0 if not recognised), hardware ID |
| `0x20` update, size `0x204` to `0x7A000` | Motors and heater off, ready word cleared, reset into the loader. As in stock there is **no reply**. A bad size gets `F3 00`, a failed flash write `E1 00` |
| `0x70` status, read only | Build, boot counts, reset cause, health of each link, faults: `gimbal_mcu/tools/a8_status.py` decodes it |
| `0x71` measurements, read only | Encoders, IMU, supply, currents, PA9 level, tick timing |
| `0x72` encoder registers, read only | All 32 of each encoder, as read twice at the start. The image cannot write one |
| `0xB0` build and health | What `a8_update.py` needs to confirm an installation |
| Anything else | `EE 00` |

* **Everything runs in the USB interrupt**, at the lowest priority, so loader entry does not need the
  main loop or the controller. It never masks interrupts except on the way into the loader, and
  control preempts it. While control itself hangs USB waits, for at most the 2 ms to the reset.
* **A host that stops reading** loses replies. It blocks nothing. One serial packet is taken per
  millisecond, which limits what a flood can cost the main loop.
* **"Serviced" is measured.** Every 20 ms the main loop pends the interrupt, which passes a canned update
  request through the real parser without acting on it. The registers must also hold their values.
* **Without the crystal there is no USB.** The image then never becomes healthy and the boot guard
  returns to the loader.
* **Second transfers.** Entry clears the ready word, so power loss in any later transfer stays in the
  loader. But the loader sets the word when a transfer *finishes* and keeps running. Starting another
  transfer in that same session and then losing power leaves a broken image that only SWD can repair.
  This image cannot prevent that; `a8_update.py` does, by requiring a restart in between.
* **Differences from stock:** priority `0xC0` instead of `0x80`, USB interrupt 19 off,
  packet buffers moved so that each receive buffer has 96 bytes, and data toggles that `SET_INTERFACE` resets.

The test model follows the STM32F1 USB peripheral and was checked by running the stock drivers on it.
It cannot show signal levels, the pull-up, 48 MHz accuracy, real host timing, chip errata or how long
an interrupt takes in cycles.

## Stalls

The tick has the highest priority and no running code masks it. Shared data is protected with
`mask_shared()`, which holds back the sensor and control interrupts only.

| Stall | Outputs off after |
| --- | --- |
| Late sensor transfer | one tick, 0.25 ms |
| Control or sensor interrupt | 2 ms, 10 ms on the internal oscillator, where motors are inhibited |
| Main loop | 50 ms |
| Core hung with all interrupts masked | watchdog, 0.1 s nominal, 132 ms with a 30 kHz oscillator |

In the bench build the last motor vector stays applied until then.

## What may reset the gimbal

Only loss of the control tick, the sensor bus, the stack or the main loop ends in a reset. Every other
fault stays where it is. These are all paths into the reset:

| Path | Trigger | In flight |
| --- | --- | --- |
| `CAUSE_CONTROL_STALL` | No control pass for 2 ms (10 ms on the internal oscillator) | Reset |
| `CAUSE_SENSOR_STALL` | No complete sensor read for 50 ms. Motors are already off after the first late one | Reset |
| `CAUSE_MAIN_STALL` | Main loop stopped for 50 ms, whichever service hangs in it | Reset |
| `CAUSE_STACK_OVERFLOW` | Guard word overwritten | Reset |
| Exception or unexpected interrupt | Code defect or memory fault. Only the sensor DMA and USB interrupts are enabled | Reset |
| Watchdog, feed withheld | Less than half the expected control passes or sensor reads in 20 ms, for 0.1 s | Reset |
| Watchdog, nobody feeds | Core hung or core clock lost | Reset, without braking first |
| `request_loader()` | Update request over USB | The USB handler turns the motors off first, then enters the loader |

These never reset, never withhold a feed and never count as a crash:

| Fault | In flight |
| --- | --- |
| Serial port stopped: receiver, transmitter or DMA | That port restarts up to 6 times in 1.3 s, then reports `FAILED` and retries once a second. One second without a fault makes it healthy again. Nothing else changes, and the last command expires as usual |
| Overrun, noise, cable unplugged or shorted | Counted in `uart_counters()`. The port is not restarted |
| USB dead | The driver restarts itself once a second. Nothing else changes |
| Heater or temperature fault | Heater off until the next power-up |
| ADC stops | Converters restart the same way, which the axes do not notice. If readings stay away for 0.2 s the bench build **stops its motors**, because supply and current are then unguarded |
| One late sensor transfer | The bench build stops its motors until a new request. Only the healthy mark is delayed |

The red LED blinks while the board is degraded. `board_health_latest()` gives the overall, serial, ADC
and USB health on the scale of the STATUS message `6B/60`. `boot_id` differs after every reset. `version`
is the version, `bench` or `diag`, and the start of the build ID. In `6B/60` failed means a fault of this
unit, such as a dead encoder or a recorded crash.

**Bench and flight rules.** `SIYI_A8_FLIGHT_RULES` selects the core's `Timing_Rule` and is the only such setting.
The profile carries it, and `rules.h` derives the board's side from it. Bench is the default.

| Event | `BENCH_RULES` | `FLIGHT_RULES` |
| --- | --- | --- |
| One sensor frame late or damaged | Motors off, new request needed | Ride through with the last vector. Two in a row stop |
| Control stands still for 1 to 5 ms | Motors off after 1 ms, reset after 2 | Motors follow the last demand |
| For 5 to 50 ms | | Motors off after 5 ms, and back about 20 ms after control is |
| For longer, or more than 100 ms added up | | Fault, motors off. A reset after 70 ms |
| No ADC reading for 0.2 s | Motors off | Fly on without current guard, reported as degraded |
| After a reset | Released until a debugger opens the gate and asks | Arm on a motion command, 300 ms after READY |

Under the flight rules a fault that stopped the motors lasts until the power is cycled. A
fault while nothing was driven clears by itself after a second, under both.

Arming needs 300 ms in READY without a break, longer than the core needs to notice a dead or frozen IMU. A
command that comes earlier, in a fault or during a save is refused and not kept. Settings reads, keep-alive
and hold never arm. How the gimbal is mounted shows only once the motors have levelled the camera, so a first
angle or rate request starts the gimbal and centres it, and the next one is followed.

**Motors off.** After a DISARM the motors stay off until the power is switched off and on, whatever any link
sends, also if it came before READY or in a fault. Settings, saves and USB loader entry go on working. The
record is two words of RAM that no start clears (`retained.h`), so it outlives the watchdog, a fault reset and
the loader. If those words are damaged the motors stay off. After a power loss they are random and count as
no DISARM, unless they still hold the whole record: after a very short break in the supply the motors can stay
off, so leave it off for some seconds. On a bench a new request from the debugger clears it. Linux sees it in
`6B/64`, MAVLink as a motor error in GIMBAL_DEVICE_ATTITUDE_STATUS, because requests to the device have no
acknowledgement, and SIYI rate and centre requests are answered with 0.

**From a stop to the drives.** DISARM takes at most 314 us from its last byte to the off compares. When a test
holds it up at each instruction until another motor update has run, at most 848 us. A stop by
the tick needs at most 124 instructions. The timers take the new compares at their next update, half a carrier
period later at most. A motor update looks for a stop and writes its nine compares with every interrupt
held back, 37 instructions at most, so nothing is driven after a stop.

**Flash and motors exclude each other.** A save is refused while motors are driven, and any request waits for
its end (`motor_hold()`). The guard's healthy mark is one word: driven motors pause for it, at 50 percent on
all phases. Its page is erased only with the controller at rest. If a settings page no longer erases, the board
goes on with the other one, notes that in flash so that no later start tries again, and reports DEGRADED.

STATUS (`6B/60`) has 44 bytes as before. Link health, calibration and horizon are in `6B/64`.

The flight rules are tested in the emulator only and still need the bench permits.

**A reset in flight.** All phases go to 50 percent within about 2 ms of a control stall, so the axes
brake. At the reset the motor pins float and the axes are free; what the drivers do with a floating
NSLEEP is unknown. Control runs again 555 ms after the reset in the emulator. Of that, 550 ms are fixed
sensor start-up waits. Loader run time and crystal start-up come on top and are not modelled. Motors
then stay released: the bench build needs a new permit and request.

**Still needed for flight after such a reset.** Nothing here re-arms by itself, and none of this exists:

* A limit on how often motors may start again, so a crash loop cannot drive.
* Proof from the retained RAM that motion was active and permitted just before the reset.
* Measured electrical offsets and winding order from storage in place of the bench permits.
* A check that encoders, IMU, supply and currents are good again, and that the joints are within travel.
* A start from the angle the axes have swung to, with a limited rate and no jump.
* A safe target until a new command arrives, since the old one has expired. STATUS `boot_id` tells
  Linux that a reset happened.
* Shorter sensor start-up waits after a reset that kept power, if the parts allow it.
* The state of the drivers while NSLEEP floats, measured.
* A higher crash limit or another rule in flight: three crashes without five healthy seconds in a row
  enter the loader, which does not stabilise.

## Inhibited because a fact is unknown

| Feature | Missing fact |
| --- | --- |
| Motor drive | Electrical zero in the encoders, winding order, driver part and PA9 polarity, motor supply, safe current |
| Trusting the stabiliser's limits | Motor strength and speed, protection thresholds, gains. `board_profile.cpp` uses invented values |
| S.Bus input | Signal inversion, function of PA8 |
| PC9 output | Its load. The bench build drives it as stock does |
