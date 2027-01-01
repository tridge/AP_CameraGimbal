# SIYI A8 Mini V3 board port

The application image for the gimbal MCU (Nations N32G4FR), behind the factory loader.
It has only run offline, in an emulator. **Do not flash it yet**: see the open points below.

```sh
make -f tools/dev.mk gimbal-mcu-port        # build/siyi_a8/locked/app.bin
make -f tools/dev.mk gimbal-mcu-port-test   # all offline tests, in parallel
```

Register values cite fact IDs such as `[heater.output]` from the evidence files
`claude-board/board.json` and `claude-motor/motor.json` in the gimble repository.

## Builds

| Build | Motors | Loader marker |
| --- | --- | --- |
| Default | Locked. No motor code is linked and the motor pins stay released | Valid |
| `SIYI_A8_MOTOR_UNLOCK=1` | Bench only, behind a runtime gate that a debugger must open | Invalid, so the loader refuses it |
| `SIYI_A8_TEST_UPDATE_ENTRY=1` | Emulator tests only | Invalid |

With `SIYI_A8_OFF_DRIVES_PA9_LOW=1` the bench build also lowers PA9 when motors go off. It is off by
default because the polarity of PA9 is unverified. The normal off state is 50 percent on all phases.

## Boot guard

The factory loader starts the application whenever the ready word is set, even after a crash. The
guard runs first after reset and records each start in the spare words of the loader's state page.

* **Three crashes in a row** clear the page and return the unit to the loader. Eight starts in a row
  that end before the healthy mark do the same, including starts ended by power loss.
* **Healthy** means five seconds in which control, sensors and main loop all kept running.
* **Recovery needs USB.** The loader does not listen on the serial links. `request_loader()` therefore
  refuses requests from them, and any request while motors run.
* **The default build never marks itself healthy**, because it has no USB driver and so no way to
  accept an update. It returns to the loader after eight power-ups.
* **New image, new count.** Marks follow an identity word made from the linker's build ID. The loader
  keeps old words in the page across an update, so marks from other images are ignored.
* **Known window.** About once in 240 healthy starts the page is erased and rewritten while the unit
  runs normally. A power cut in those few tens of milliseconds leaves the unit in the loader.
* **Not covered:** a fault or hang inside the guard itself before it records the start.

## Inhibited because a fact is unknown

| Feature | Missing fact |
| --- | --- |
| Motor drive | Electrical zero in the encoders, winding order, driver part and PA9 polarity, motor supply, safe current |
| Controller output | Roll travel, safe voltage, speed and acceleration limits, gains |
| Applying the factory IMU calibration | The correction formula is only partly recovered. Readings are scaled, not corrected |
| S.Bus input | Signal inversion, function of PA8 |
| PC9 output | Its load. The bench build drives it as stock does |

If the core hangs with interrupts masked, only the watchdog ends it, after about 2 s. In the bench
build the last motor vector stays applied for that time.
