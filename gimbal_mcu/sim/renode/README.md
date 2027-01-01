# Inhibited A8 diagnostic

Run `make -f tools/dev.mk gimbal-mcu-renode-test` from the repository root.
The gate writes `build/gimbal_mcu/<UTC run ID>/6/report.json`, the exact build
commands in `test.log`, the ELF, map, Robot output, monitor scripts, Renode logs
and per-machine NDJSON. A fresh run never reuses a previous ELF or check result.
The Robot results cover individual scenarios only. The gate remains **blocked**
and exits nonzero with the temporary controller.

The bring-up combination is Arm GNU 10-2020-q4-major, Renode 1.16.1.7496
(build 2a060779-202608220408) and Robot Framework 7.5.1. Confirm these pins
again on the first run with the portable controller. Renode discovery tries
`RENODE`, PATH and the ArduPilot selected cache entry in order. To prepare
a missing local Robot environment, run these commands from the repository root.

```sh
python3 -m venv build/gimbal_mcu/robot
build/gimbal_mcu/robot/bin/python -m pip install robotframework==7.5.1
```

## Boundaries

Replace the implementation in `boards/siyi_a8_diag/controller_adapter.h`
when the portable source lands. Keep the adapter's sample, inspection fields,
clear and step interface. Export the actual version in `diagnostic_algorithm`.
The gate also checks for a linked `Gimbal::Controller::step` symbol. The C11
PID is linked and tested on the host. The stub never computes a drive demand.

All devices and addresses are synthetic. No code here opens a hardware port.
The polled PL011 substitutes a byte FIFO without line pacing. The fixture uses
A8 v2 6B/16 with SDK 0D, echoes both sequences and returns twelve zero payload
bytes. F0 and F1 are synthetic arm and clear requests. Motion is always rejected.
UART bytes are logged at the virtual transmitter. Raw controller requests are
sampled at the completion watchpoint before the next interrupt. Write traps
cover all byte lanes in both 16-byte output banks from machine creation.
RN-08 writes zero to all eight registers from the monitor in an isolated machine.

Time comes from Renode. A cold ID and retained reset counter distinguish boot
epochs. The IRQ hook measures entry, the handler hook checks active exception
15 and the trace watchpoint timestamps completion. A zero duration means the
observations landed in the same 10 µs quantum. Virtual durations and the 4 KiB
stack reservation cannot establish physical timing or stack usage.
