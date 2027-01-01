# Review guide: gimbal firmware for the SIYI A8 mini

**Work in progress. Do not install it.** It has only run in simulation and emulation, never on a gimbal.

This replaces the program in the gimbal's motor controller (Nations N32G4FR, Cortex-M4F, 144 MHz). The camera's own
computer runs separate software in `camera_app/`. The firmware is C++17 with a little ARM assembly. Tests are
Python and C++.

## Read in this order

| File | What to look for |
| --- | --- |
| `boards/siyi_a8/README.md` | Pins, timing, priorities, and which values come from stock |
| `boards/siyi_a8/motor.cpp` | Everything that drives the motors. Can they be on when they should be off? |
| `boards/siyi_a8/control.cpp` | When motors may start, and why they stop |
| `boards/siyi_a8/boot_guard.cpp` | Crash recovery. Can a bad image lock the owner out of USB? |
| `boards/siyi_a8/startup.cpp`, `clock.cpp`, `settings_flash.cpp` | Startup, clocks and flash writes |
| `core/` | Attitude estimate, stabilising, pointing, protections |
| `protocols/` | MAVLink, SIYI and camera links |
| `tools/a8_update.py`, `docs/install.md` | The installer and the owner's instructions |

The motor settings and limits are copied from stock firmware 0.4.9. The table, with addresses, is
`firmware/evidence/motor-hardware/spec.md` on branch `re-full-control` of `fredgaffey/gimble-rev`.

## Questions that matter most

1. Could anything damage a motor, its driver or the board? The MCU adds no dead time. We assume that the driver does.
2. Could any failure leave the gimbal without USB recovery?
3. Are the clock, flash and timer settings right for this chip? Emulation cannot prove them.
4. Is anything wrong in the interrupt priorities, or in data shared between the 4 kHz tick and control?

## Known to be unfinished

* `core/`: some protections can still switch off a healthy motor. The fixes are on `gimbal-mcu-stab`.
* The full test run on this exact version has not finished. Motor direction, currents and timing are unmeasured.
* `gimbal-mcu-better-control`, `-tuning-rig`, `-thermal` and `-selfupdate` are early work. No need to review them yet.

## Build and test

```sh
git clone -b gimbal-mcu-for-review https://github.com/fredgaffey/AP_CameraGimbal
git clone https://github.com/fredgaffey/gimble-rev
cd AP_CameraGimbal
make -f tools/dev.mk gimbal-mcu-core-test     # needs a C++ compiler and Python
make -f tools/dev.mk gimbal-mcu-port          # needs Arm GCC (arm-none-eabi). Builds the locked image

pip install unicorn==2.1.4                    # the board tests run the real image in emulation
export A8_MCU_IMAGE=$PWD/../gimble-rev/firmware/share/SIYI-A8-mini-V3-N32G4FR-full-512KiB.bin
python3 -B gimbal_mcu/boards/siyi_a8/tests/suite.py off-wins motor-equal-0    # single cases by name
```

The full board suite takes more than 20 minutes on a fast laptop. Run single cases first.

## If an AI model does the review

* **Review only.** Do not flash, connect to a gimbal, push, or open issues and pull requests.
* Work through one file or one question at a time, and read the callers too. The whole project is too much for one pass.
* Do not trust comments, documents or passing tests, including ours. The code was largely written by an AI model, so
  it may share your blind spots. Check claims against the chip's documents and the original firmware.
* Look for what the tests do **not** cover. A test that cannot fail proves nothing.
* Reproduce a fault with a small test when you can. Otherwise call it a suspicion.
* Report each finding with: severity, `file:line`, the exact sequence that goes wrong, what happens to the hardware,
  how you checked it, and how sure you are. Real faults first. Leave out style.
* Say what you did not check.
* A person must confirm the hardware facts: driver dead time, pin wiring, motor supply, and motor direction.
