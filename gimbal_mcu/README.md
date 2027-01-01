# Gimbal MCU development

Start with the [portable controller specification](../docs/gimbal-mcu.md) and
[ordered build and test plan](../docs/gimbal-mcu-plan.json). These describe
planned work. The tests and code available today are described below.

This is the experimental controller inside AP_CameraGimbal. Run its tests from the
repository root with a host C compiler, Python 3 and Make.

```sh
make -f tools/dev.mk gimbal-mcu-test
```

The test target builds [axis_pid.c](axis_pid.c) as a host library in
`build/gimbal_mcu/`. The same C11 source can compile for Cortex-M4. Each joint
owns its integral state. The caller supplies a position error in radians,
measured speed in radians per second and sample interval in seconds. The output
is bounded torque. An invalid sample resets the integrator and returns failure.

[MechanicalA8](simulation.py) reuses the [SITL gimbal](../sitl/gimbal_sim.py)
for A8 private UART framing, SIYI commands, target limits and mounting transforms.
The host advances independent roll, pitch and yaw joints in 1 ms steps. The
controller sees simulated joint angles and rates. A torque pulse tests recovery.

The offline tuner searches a small grid per axis and scores integrated absolute
angle error. It rejects excessive overshoot and final error. It keeps the baseline
unless a candidate improves both the nominal response and a reversed step with
25% more inertia. Tests check a third load independently.

All gains and mechanical parameters are synthetic. The model omits axis coupling,
motor electronics, encoder noise and physical stops. The test target has no
motor output or flashing path. The default SITL simulator and camera release
packages are unchanged.
