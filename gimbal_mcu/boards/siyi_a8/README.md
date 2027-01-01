# SIYI A8 Mini V3 board port

The application image for the gimbal MCU (Nations N32G4FR), behind the factory loader.
It has only run offline, in an emulator. **Do not flash it yet**: see the open points below.

```sh
make -f tools/dev.mk gimbal-mcu-port        # build/siyi_a8/locked/app.bin
make -f tools/dev.mk gimbal-mcu-port-test   # all offline tests, in parallel; a blocked test is not a pass
```

Register values cite fact IDs such as `[heater.output]` from the evidence files
`claude-board/board.json` and `claude-motor/motor.json` in the gimble repository.

## Builds

| Build | Motors | Loader marker |
| --- | --- | --- |
| Default | Locked. No motor code is linked and the motor pins stay released | Valid |
| `SIYI_A8_MOTOR_UNLOCK=1` | Bench only, behind a runtime gate that a debugger must open | Invalid, so the loader refuses it |
| `SIYI_A8_HEATER=1` | No change. Turns on the IMU heater, whose gains are unmeasured. Off by default | Valid |
| `SIYI_A8_USB_LOADER_ENTRY=1` | No change. Needs a linked USB driver, see below | Valid |
| `SIYI_A8_TEST_UPDATE_ENTRY=1` | Emulator tests only | Invalid |

With `SIYI_A8_OFF_DRIVES_PA9_LOW=1` the bench build also lowers PA9 when motors go off. It is off by
default because the polarity of PA9 is unverified. The normal off state is 50 percent on all phases.

## Boot guard

The factory loader starts the application whenever the ready word is set, even after a crash. The
guard runs first after reset and records each start in its own flash page, `0x0807D000`, the last of
the application window. An image must therefore end below that address; the linker checks it.

* **Three crashes in a row** return the unit to the loader. A crash needs evidence: a fault record in
  RAM, or a watchdog reset. The loader clears the reset causes only after a watchdog reset.
* **Starts that merely ended**, by power loss or by a crash without evidence, are neutral up to a
  limit: 32 in a row with USB loader entry, 8 without.
* **Healthy** means five seconds in which control, sensors, serial ports and main loop all kept
  running. Armed motors are not needed. It clears both counts.
* **The healthy mark needs a USB driver.** Only a build with `SIYI_A8_USB_LOADER_ENTRY=1` contains it,
  and that build does not link without the driver's `usb_loader_entry()`. The driver must also have
  called `usb_entry_report()` within the last 0.1 s. No host needs to be connected. Without the driver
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

## Stalls

The tick has the highest priority and no running code masks it. Shared data is protected with
`mask_shared()`, which holds back the sensor and control interrupts only.

| Stall | Outputs off after |
| --- | --- |
| Late sensor transfer | one tick, 0.25 ms |
| Control or sensor interrupt | 2 ms, 10 ms on the internal oscillator, where motors are inhibited |
| Main loop | 50 ms |
| Core hung with all interrupts masked | watchdog, 0.1 s nominal, 132 ms with a 30 kHz oscillator |

The last row was 2 s. In the bench build the last motor vector stays applied for that time.

## Inhibited because a fact is unknown

| Feature | Missing fact |
| --- | --- |
| Motor drive | Electrical zero in the encoders, winding order, driver part and PA9 polarity, motor supply, safe current |
| Controller output | Roll travel, safe voltage, speed and acceleration limits, gains |
| Applying the factory IMU calibration | The correction formula is only partly recovered. Readings are scaled, not corrected |
| S.Bus input | Signal inversion, function of PA8 |
| PC9 output | Its load. The bench build drives it as stock does |
