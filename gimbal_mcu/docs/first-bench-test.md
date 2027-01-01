# First bench test: motors locked

Follow this list from top to bottom. You do not need `install.md` for it.

This replaces the gimbal MCU firmware with an image that **cannot move the motors**. It shows that the
sensors, the links, USB recovery and the way back to stock work. It does not stabilize. Do not fly it.

**(U)** marks what only a simulation has shown. No part of this has run on a gimbal.

## Have ready

* **A full 512 KiB flash backup of this unit, read by SWD**, whose checksum still matches, and the SWD probe
  that made it. Without them, stop here. They are the only way back if USB recovery fails.
* **The stock gimbal image**, 0.4.9 or 0.4.12. Unpack SIYI's pack and use the file named
  `A8 mini Gimbal Firmware ... .bin`.
* **Either camera firmware**: stock, or this project's. Only the second part of step 7 needs this project's.
  `install.md`, steps 2 to 4, says how to build and install it. It has not run on a camera yet.
* **A current-limited supply** at 12 V. First run stock and note its highest current. Set the limit a
  little above that. Too low a limit can cut power while flash is being written.
* **The camera held** by foam or a clamp, so that it can neither fall nor swing. Vehicle disarmed, no
  propellers, nothing else connected to the gimbal.
* A USB-C data cable, and a Linux computer with Python 3.9 or newer. Close other programs that use serial ports.

The microSD card cannot do this. It installs the camera application only; the gimbal MCU needs USB.

## Steps

Unpack the package and run the commands in its folder, where `manifest.json` is. `STOCK_FILE` is your stock image.
On a Mac use `shasum -a 256 -c` for the first line.

1. **Check the files.** Nothing is connected. Expect `OK` for every file, then `All file checks passed` twice.

   ```sh
   sha256sum -c SHA256SUMS
   python3 tools/a8_update.py check . --allow-diagnostic
   python3 tools/a8_update.py check STOCK_FILE
   ```

2. **Start stock once.** Power first, then USB. Expect normal stabilizing. Then run
   `python3 tools/a8_update.py identify`. Expect `Found: A8 mini, stock ...` **(U)**.

3. **Dry run.** `python3 tools/a8_update.py install . --stock STOCK_FILE --allow-diagnostic`. Expect
   `Dry run. Nothing was written.` The flag is needed because this image is a diagnostic one.

4. **Install.** Add `--write` and type the line it asks for. Expect a limp camera and a percentage that
   reaches 100 **(U)**. Do not touch the cables until it says `DO THIS NOW`. Then unplug USB **and** power,
   wait 5 seconds, connect power, then USB in the same socket. Expect `SUCCESS` within a minute **(U)**.
   It also means that the gimbal recorded that USB reaches it. Without that record, the gimbal
   waits in its loader after a few starts **(U)**. If you were too slow, restart and run `identify`. Your version
   and `HEALTHY` mean that it worked.

5. **Look and feel.** Expect limp motors, no sound, no heat, a blinking LED and less current than stock **(U)**.

6. **Save the measurements before anything else.**
   `python3 tools/a8_status.py measure --out my-gimbal-PRIVATE.json`. Expect `Saved 100 samples` and no
   `PROBLEM` line **(U)**. Keep two copies. **Do not publish this file.** It holds this unit's encoder zeros,
   which are not in the flash backup. Then check:
   * Restart and save again under a new name. `zero_registers` of each encoder must be the same.
   * `accel_g` has a total near 1 and `gyro_dps` is near 0 at rest. `supply_v` agrees with a voltmeter.
   * Counts change smoothly when you turn each joint by hand, one at a time.
   * `gimbal_time_over_computer_time` is between 0.99 and 1.01. Note `pa9_level`.

7. **Links.** `python3 tools/a8_status.py status`. Expect `healthy` and `board: ok` **(U)**. With this project's
   camera firmware, its web page should show version `0.0.1-diag-...`, and a configuration fault **(U)**. The fault is
   expected: it says that this image cannot move.

8. **Ten restarts**, each with at least 10 seconds of power. Expect `status` to answer every time, with
   `unfinished_boots` at 0 or 1 and `crashes` at 0 **(U)**. After many short starts in a row it waits in its
   loader. Step 9 still works then **(U)**.

9. **Back to stock.** `python3 tools/a8_update.py restore STOCK_FILE --write`, then as in step 4. Expect
   `SUCCESS. The gimbal runs stock` **(U)**. Restart and compare with step 2.

## Stop if

* a motor moves, hums or gets warm, or the current is above what stock used: cut the power at once. The driver
  inputs float with this image, and nobody has measured what the drivers do then;
* a command ends in `STOPPED`: do what its `NEXT` line says, and nothing else;
* there is a `PROBLEM` line, or a check in step 6 fails: go to step 9;
* USB finds nothing after two restarts and a second cable: switch the power on for two seconds and off
  again, **33 times in a row**, without stopping early to look. Then run `identify` **(U)**. It should find the
  loader, and step 9 works. Only if it still finds nothing, write the whole backup back by SWD.

**Never start a second transfer without the restart that the tool asks for**, and do not exchange gimbals
while it runs. A power cut during such a transfer leaves an image that only SWD can repair. In a transfer
with that restart, the power may fail at any time: the loader then waits for a new one **(U)**. The tool
refuses to write until it has seen the loader restart. Do not write with any other tool.

## Later, and not with this package: polarity at 0.5 V

This image has no motor code. Polarity needs the separate bench build, which is loaded by SWD. In short:
check with a scope which level of PA9 wakes the drivers, and that the phases idle at 50 percent. Then, with a low
current limit and one axis free, apply 0.5 V open loop. Raising the electrical angle by one turn should lower
that encoder's count by 1024 **(U)**. Stop if it does not. Save the measurements of step 6 first.
