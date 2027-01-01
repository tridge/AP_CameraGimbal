# SIYI A8 Mini V3 board port

The application image for the gimbal MCU (Nations N32G4FR), behind the factory loader.
It has only run offline, in an emulator. **Do not flash it yet**: see the open points below.

```sh
make -f tools/dev.mk gimbal-mcu-port        # build/siyi_a8/locked/app.bin
make -f tools/dev.mk gimbal-mcu-port-test   # all offline tests, in parallel; a blocked test is not a pass
make -f tools/dev.mk gimbal-mcu-port-bench-motors  # bench only, build/siyi_a8/bench-motors
make -f tools/dev.mk gimbal-mcu-usbdev-test # USB, against the original loader and stock applications
```

Register values cite fact IDs such as `[heater.output]` from the evidence files
`claude-board/board.json` and `claude-motor/motor.json` in the gimble repository.

## Builds

| Build | Motors | Loader marker |
| --- | --- | --- |
| Default | Locked. No motor code is linked and the motor pins stay released | Valid |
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
| `0x00` | Tick, 4 kHz | Asks for a sensor round, counts lost frames, watches for stalls. Never masked |
| `0x40` | Sensor interrupt | Reads IMU and encoders. Then `motor_tick()` turns the newest complete demand into nine compares |
| `0x80` | Control, every frame | `control.cpp`: disarm, arming, the core's `Pointing`, new demand, status |
| `0xC0` | USB | |
| none | Main loop | `integration.cpp`: both serial links, settings, ADC, heater, watchdog |

Stock also reads, controls and drives at 4 kHz. Neither firmware has a 10 kHz motor tick.

* **Control may be late.** Motors keep following the rotor with the last demand. A frame that arrives
  while control is busy is skipped and counted. That shows as degraded for a second. If control has
  finished nothing for 1 ms the motors go off, and after 2 ms the board resets.
* **Shared records** are copied whole while their most urgent user is held back. The case
  `path-shared-data` checks this on every access.
* **A damaged sensor round gives no frame.** Encoder replies have no parity or status that the evidence
  shows, so a round starts with an empty receiver, counts its bytes and ends with the IMU identity.
* **Disarm** turns the motors off at once in the main loop and is passed to control, which obeys before
  its next step. Nothing received later overtakes it.
* **Timing is an estimate** from counted instructions, see `path-timing`. Control takes 49 us on
  average and 61 at worst without wait states, and every interrupt of one tick together 83. If every
  fetch had to wait for flash these would be 109, 138 and 203, still inside the 250 us. A core another
  30 percent slower misses deadlines, and the motors go off. Measure it on the part.

## Settings

Two flash pages, `0x0807C000` and `0x0807C800`, hold numbered records with a CRC. Saving only programs
blank words, and only with motors off and the controller at rest. Pages are erased at start alone, before
sensors and motors run. One start has room for 15 to 55 saves, after that saving fails until the next one.

## Boot guard

The factory loader starts the application whenever the ready word is set, even after a crash. The
guard runs first after reset and records each start in its own flash page, `0x0807D000`, the last of
the application window. Settings lie below it, so an image must end below `0x0807C000`; the linker checks it.

* **Three crashes in a row** return the unit to the loader. A crash needs evidence: a fault record in
  RAM, or a watchdog reset. The loader clears the reset causes only after a watchdog reset.
* **Starts that merely ended**, by power loss or by a crash without evidence, are neutral up to a
  limit: 32 in a row with USB loader entry, 8 without.
* **Healthy** means five seconds in which control, sensors and main loop all kept running. Armed
  motors are not needed, and serial, ADC and heater faults do not matter. It clears both counts.
* **The healthy mark needs a USB driver.** Only a build with `SIYI_A8_USB_LOADER_ENTRY=1` contains it,
  and that build does not link without the driver's `usb_loader_entry()`. The driver must also have
  called `usb_entry_report()` within the last 0.1 s. No host needs to be connected. Once an image has
  been marked healthy, a later USB fault no longer counts against it. Without the driver
  the fallback after eight starts is the only way to install another image, so it stays.
* **Recovery needs USB.** The loader does not listen on the serial links. `request_loader()` therefore
  refuses requests from them, and any request while motors run.
* **New image, new count.** Marks follow an identity word made from the linker's build ID.

### Why 32 and 8

A higher limit tolerates more short starts on a weak battery, but lets a crash that leaves no evidence
repeat more often. Such a crash needs RAM loss as well, because every fault path and the watchdog leave
evidence. 32 costs at most 32 manual power cycles in that rare case. One start that stays up for about
six seconds clears the count. A build without USB loader entry can still be stranded by eight dips;
that is the price of its only way back.

### Flash writes and power loss

Normal running never erases the loader's page, so a power cut cannot lose the ready word. The guard
erases its own page about once in 240 healthy starts: after the healthy mark, with motors off and a
fresh supply reading above 10 V. A cut there loses the count and nothing else. The loader's page is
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
| `0x70` status, read only | Build, boot counts, reset cause, health, faults: `gimbal_mcu/tools/a8_status.py` decodes it |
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
* **Differences from stock:** priority `0xC0` instead of `0x80`, USB interrupt 19 off.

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
and USB health on the scale of the STATUS message `6B/60`. It ends with the
single links and the axes that lack a usable calibration. `boot_id` differs after every reset and `version` is the build ID.

**Bench and flight rules** are named in `rules.h`. Bench is the default.

| Event | `BENCH_RULES` | `FLIGHT_RULES` |
| --- | --- | --- |
| One sensor frame late or damaged | Motors off, new request needed | Ride through with the last vector. Two in a row stop |
| No ADC reading for 0.2 s | Motors off | Fly on without current guard, reported as degraded |
| After a reset | Released until a debugger opens the gate and asks | Arm when somebody commands motion |

Under the flight rules a fault that stopped the motors lasts until a DISARM, then new motion arms again. A
fault while nothing was driven clears by itself after a second, under both.

The flight rules are tested in the emulator only and still need the bench permits.

**A reset in flight.** All phases go to 50 percent within about 2 ms of a control stall, so the axes
brake. At the reset the motor pins float and the axes are free; what the drivers do with a floating
NSLEEP is unknown. Control runs again 552 ms after the reset in the emulator. Of that, 550 ms are fixed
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
