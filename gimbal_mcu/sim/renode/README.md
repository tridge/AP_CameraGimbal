# Renode checks of the compiled controller

Run from the repository root. Both images link the real `Gimbal::Controller`.

```sh
make -f tools/dev.mk gimbal-mcu-renode-test        # task 6, RN-01 to RN-08
make -f tools/dev.mk gimbal-mcu-renode-plant-test  # task 7, RN-09 to RN-11
```

Each run writes `build/gimbal_mcu/<UTC run ID>/<6 or 7>/report.json`, the build commands
in `test.log`, the ELF, map, Robot output, Renode logs and NDJSON traces. Missing tools give
`blocked` and a nonzero exit. The runner proves from the map, symbols and disassembly that
the image calls the portable controller, and refuses an image whose embedded profile,
protocol or algorithm does not match `platform.json` or `plant.json`.

Tested with Arm GNU 10-2020-q4-major, Renode 1.16.1.7496 (build 2a060779-202608220408) and
Robot Framework 7.5.1. Renode is looked up in `RENODE`, PATH and the ArduPilot cache.

```sh
python3 -m venv build/gimbal_mcu/robot
build/gimbal_mcu/robot/bin/python -m pip install robotframework==7.5.1
```

## Task 7 exchange

`boards/sim_a8_renode` is a separate, simulation-only image. Its only torque output is the
mailbox in `mailbox.h`. The task 6 bus monitors stay active. For each tick `plant.py` writes
one request, lets Renode run one period, validates the single committed response and then
steps the host plant once. Any bad exchange freezes the plant and ends the run.

- RN-09 repeats three seeded runs and replays their files through the native controller.
  It fails if the seeds stop covering motion, saturation or motion faults.
- RN-10 steps each axis at each load, expires a rate and its lease, and reverses each motor.
- RN-11 spoils one field or commit per run. Two cases use firmware changed to commit twice
  or not at all. The replayed and old-epoch responses are put in the mailbox by the monitor.

Firmware answers only a request with the right schema, epoch, tick and time. A wrong request
therefore shows up as a missing response.

## Boundaries

All devices and addresses are synthetic. No code here opens a hardware port.
The polled PL011 substitutes a byte FIFO without line pacing. The fixture uses
A8 v2 6B/16 with SDK 0D, echoes both sequences and returns twelve zero payload
bytes. F0 and F1 are synthetic arm and clear requests. Motion is always rejected.
UART bytes are logged at the virtual transmitter. Raw controller requests are
sampled at the completion watchpoint before the next interrupt. Write traps
cover all byte lanes in both 16-byte output banks from machine creation.
RN-08 writes zero to all eight registers from the monitor in an isolated machine. It also
runs two broken images, one that arms the controller and one that writes an output register.

Time comes from Renode. A cold ID and retained reset counter distinguish boot
epochs. The IRQ hook measures entry, the handler hook checks active exception
15 and the trace watchpoint timestamps completion. A zero duration means the
observations landed in the same 10 µs quantum. Virtual durations and the 4 KiB
stack reservation cannot establish physical timing or stack usage.
