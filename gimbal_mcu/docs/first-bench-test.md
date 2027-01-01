# First bench test: motors locked

This replaces the gimbal MCU firmware with an image that **cannot move the motors**. It shows that the
sensors, the links, USB recovery and the way back to stock work. It does not stabilize. Do not fly it.

**(U)** marks everything that only a simulation has shown. No part of this has run on a gimbal.

## Have ready

* **A full 512 KiB flash backup of this unit, read by SWD**, and the SWD probe that made it. If you
  have a backup, prove it: its checksum file must match, and step 1 must accept it. Without one, stop here.
  It is the only way back if USB recovery fails, and it holds this unit's calibration.
* **The stock image**, 0.4.9 or 0.4.12. The backup also works if it holds 0.4.9.
* **A current-limited supply** at 12 V. First run stock and note its highest current. Set the limit a
  little above that. Too low a limit can cut power while flash is being written.
* **The camera held** by foam or a clamp, so that it can neither fall nor swing. Vehicle disarmed, no
  propellers, nothing else connected to the gimbal.
* A USB-C data cable, and a Linux computer with Python 3.9 or newer.

The microSD card cannot do this. It installs the camera application only; the gimbal MCU needs USB.

## Steps

Run the commands in the unpacked package folder. `STOCK` is your stock image.

1. **Check the files.** Nothing is connected.

   ```sh
   sha256sum -c SHA256SUMS
   python3 tools/a8_update.py check . --allow-diagnostic
   python3 tools/a8_update.py check STOCK
   python3 tools/a8_update.py check YOUR_BACKUP
   ```

   Expect `OK` for every file, then `All file checks passed` each time. A backup that holds 0.4.12 is
   refused by the last command. Its checksum then has to be enough.

2. **Start stock once.** Power first, then USB. Expect normal stabilizing. Then run
   `python3 tools/a8_update.py identify`. Expect `Found: A8 mini, stock ...` **(U)**.

3. **Dry run.** `python3 tools/a8_update.py install . --stock STOCK --allow-diagnostic`. Expect
   `Dry run. Nothing was written.` The flag is needed because this image is a diagnostic one.

4. **Install.** Add `--write` and type the line it asks for. Expect the camera to go limp and the percentage
   to reach 100 **(U)**. Do not touch the cables until it says `DO THIS NOW`. Then unplug USB **and** power,
   wait 5 seconds, connect power, then USB in the same socket. Expect `SUCCESS` within a minute **(U)**.

5. **Look and feel.** Expect limp motors, no sound, no heat, a blinking LED and less current than stock **(U)**.

6. **Save the measurements before anything else.**

   ```sh
   python3 tools/a8_status.py measure --out my-gimbal-PRIVATE.json
   ```

   Expect `Saved 100 samples` and no `PROBLEM` line **(U)**. Keep two copies. **Do not publish this file.**
   It holds the encoders' electrical zeros, which are not in the flash backup. Then check in it:
   * `zero_registers` of each encoder is the same in a second run with a new file name, after a restart.
   * `accel_g` has a total near 1 and `gyro_dps` is near 0 at rest. `supply_v` agrees with a voltmeter.
   * Counts change smoothly when you turn each joint by hand, one at a time.
   * `gimbal_time_over_computer_time` is between 0.99 and 1.01.
   * Note `pa9_level`. It shows how the board holds the motor drivers' enable line when nobody drives it.

7. **Links.** `python3 tools/a8_status.py status`. Expect `healthy` and `board: ok` **(U)**. With this
   project's camera application, its web page shows version `0.0.1-diag-...`, health ok, state fault and a
   configuration fault **(U)**. That fault is expected: it is what keeps this image from moving. Motion commands do nothing.

8. **Ten restarts.** Leave power on for at least 10 seconds each time. Expect `status` to answer every
   time, with `unfinished_boots` at 0 or 1 and `crashes` at 0 **(U)**. Starts shorter than five seconds count: 32
   in a row send the gimbal to its loader, where step 9 still works.

9. **Back to stock.** `python3 tools/a8_update.py restore STOCK --write`, then as in step 4. Expect
   `SUCCESS. The gimbal runs stock` **(U)**. Restart and compare with step 2: level horizon, smooth motion.

## Stop if

* a motor moves, hums or gets warm, or the current is above what stock used: cut the power at once;
* a command ends in `STOPPED`: do what its `NEXT` line says, and nothing else;
* there is a `PROBLEM` line, or the checks in step 6 fail: go to step 9;
* USB finds nothing after two restarts and a second cable: only SWD can help now. Write the whole backup back.

**Never start a second transfer without the restart that the tool asks for.** A power cut during such a
transfer leaves an image that only SWD can repair. Do not use another tool to write.

## Later, and not with this package: polarity at 0.5 V

Before motors are enabled, someone must show which way they pull. This image cannot do that, because it has no
motor code. It needs the separate bench build, which the loader refuses, so it is loaded by SWD. In short:
check with a scope which level of PA9 wakes the drivers, and that the phases idle at 50 percent. Then, with a low
current limit and one axis free, apply 0.5 V open loop. Raising the electrical angle by one turn should lower
that encoder's count by 1024 **(U)**. Stop if it does not. Do this only with the measurements from step 6 saved.
