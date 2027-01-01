# Install the gimbal firmware over USB, or go back to stock

**Nobody has tried this on a real gimbal.** Every step marked *(untried)* has only run in
simulation or has not run at all. Do not use it on a gimbal you cannot afford to lose.

This changes the gimbal firmware only. The camera has its own firmware, installed from microSD.

## Order

1. **Camera first**, from microSD. The new camera firmware works with stock gimbal firmware.
2. **Then the gimbal**, over USB, as below.

Returning to stock goes the other way: the gimbal first, then the camera.

With new gimbal firmware and an old camera build the gimbal stays limp. Its motors stay off until the camera
has shown that it knows this firmware, and no request moves anything. Install the new camera firmware and
restart. Nothing is damaged. *(simulation only)*

## What you need

* An A8 mini with stock gimbal firmware 0.4.9 or 0.4.12, and its normal power supply.
* A USB-C cable that carries data.
* A Linux or macOS computer with Python 3.9 or newer. Nothing else to install.
* The replacement package, and a stock image to go back to. The tool knows stock 0.4.9 and 0.4.12.
  A full 512 KiB chip capture that holds stock 0.4.9 also works.

Run the commands from `gimbal_mcu/tools`. Each run writes a log file in the current folder. The log
leaves out the unit's identifier.

## First install

1. **Check the files.** No gimbal is needed.

   ```sh
   python3 a8_update.py check PACKAGE
   python3 a8_update.py check STOCK_FILE
   ```

   You should see `All file checks passed` twice. If not, download the file again. Do not continue.

2. **Connect the gimbal** *(untried)*. Disarm the vehicle and remove the propellers. Support the
   camera, because it goes limp during the install. Connect power first, then USB. Unplug any other
   A8 mini.

3. **See what is connected** *(untried)*.

   ```sh
   python3 a8_update.py identify
   ```

   You should see `Found: A8 mini, stock 0.4.9, unit ...` and four characters.
   * `No A8 mini was found`: check the power, then try another cable.
   * `No permission`: on Linux, add yourself to the group named in the message and log in again.
   * `Another program is using`: close other serial programs. On Linux, ModemManager can hold a new
     port for a short time. Wait a minute and try again.

4. **Do a dry run** *(untried)*. This writes nothing.

   ```sh
   python3 a8_update.py install PACKAGE --stock STOCK_FILE
   ```

   You should see `Dry run. Nothing was written.`

5. **Install** *(untried)*.

   ```sh
   python3 a8_update.py install PACKAGE --stock STOCK_FILE --write
   ```

   Type the line the tool shows, exactly. You should then see `Writing` and a rising percentage. Do
   not unplug anything while it counts.

6. **Restart when asked** *(untried)*. When you see `DO THIS NOW`, unplug USB and power. Wait
   5 seconds. Connect power first, then USB in the **same socket**. You have five minutes.

   If it says that the gimbal kept its power, one of the two cables was still connected. Repeat.

7. **Wait for `SUCCESS`** *(untried)*. The gimbal has then reported the right version and build three
   times in a row, no faults, and that it recorded that USB can reach it. Any other ending is not a
   success. Follow the `NEXT` line.

**If USB never works with the new firmware** *(untried)*, the gimbal goes back to its factory loader by
itself: switch it on nine times, for two seconds or longer. Once `SUCCESS` was shown, normal use without a
cable does not count, and 33 starts of about two seconds in a row do the same.

**Diagnostic packages.** A package whose motors are locked is refused without `--allow-diagnostic`. The
gimbal stays limp with it until you restore stock. Use [first-bench-test.md](first-bench-test.md) for it.

**Running motors.** The replacement firmware does not refuse an update while its motors run. It turns them
off and restarts. The tool therefore asks first, and you must type `turn the motors off`.

Success does not show that the motors are safe. Follow the separate bench test before powered movement.

## Go back to stock

*(untried)* This works from the replacement firmware and from the factory loader.

```sh
python3 a8_update.py restore STOCK_FILE            # dry run
python3 a8_update.py restore STOCK_FILE --write
```

Follow steps 5 to 7 above. You should see `SUCCESS. The gimbal runs stock` and the version. Then
check that the gimbal stabilizes as before. The tool never writes to the calibration pages, but it
cannot read them back. Settings saved by the replacement firmware also stay in the gimbal. Stock does not
use them, and the replacement finds them again if you install it later. If they are ever damaged it uses
its built-in values.

## If it stops

Every failure prints three lines: `STOPPED` (why), `STATE` (how the gimbal is now) and `NEXT` (what to do).

| Exit status | State | What to do |
| ---: | --- | --- |
| 0 | The command finished | Nothing |
| 2 | Gimbal firmware not changed | Fix the problem and run the command again |
| 3 | In the factory loader. It does not stabilize. It is not damaged | Run the same command again, or restore stock |
| 4 | Written or nearly written, but not confirmed. Do not fly | Restart it as in step 6, run `identify`, then restore stock if in doubt |

* **Found in the factory loader.** The tool asks you to restart the gimbal before it writes, and checks
  that it did. Skipping this could leave a gimbal that only SWD can recover. Never exchange gimbals while
  the tool runs. In its loader a gimbal does not say which one it is.
* **`Another run of this tool is active`.** Only one run is allowed at a time on a computer.
* **`The new firmware did not start`.** Do not install that package again. Restore stock.
* **Nothing is found after two restarts and a second cable.** If a replacement was installed, switch the
  power on for two seconds and off again, 9 times, or 33 times if `SUCCESS` was ever shown *(untried)*.
  It should then wait in its loader, and `restore` works. If not, recovery needs an SWD probe on the gimbal board.
