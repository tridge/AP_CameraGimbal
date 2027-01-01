# Install this project's firmware on an A8 mini, or go back to stock

**Nobody has tried this on a real camera or gimbal.** The camera package was built once as a trial, but it has
not run on a camera. The gimbal steps have only run in simulation. Do not use a gimbal you cannot afford to lose.

**There is no release package for the gimbal yet.** The only one has `motors-locked` in its name and is for
a bench test. Step 1 works with it, and then sends you to the bench test.

The A8 mini has two firmwares. The camera's comes from a microSD card, the gimbal's over USB. The card cannot
install the gimbal's.

## Have ready

* An A8 mini with **camera v0.3.7 and gimbal 0.4.9**. Only this stock pair has been studied with both of our
  firmwares. SIYI ships gimbal 0.4.12 with camera v0.3.8: put camera v0.3.7 on first, with SIYI's own card
  file. The gimbal tool also accepts 0.4.12, as a start and as the way back.
* SIYI's card file for camera v0.3.7, and SIYI's gimbal firmware. Unpack SIYI's pack and use the file named
  `A8 mini Gimbal Firmware ... .bin`. Below it is called `STOCK_FILE`.
* **A full 512 KiB flash backup of this unit's gimbal board, read by SWD, and the probe that made it.** Until
  someone has tried USB recovery on a real gimbal, do not start without them.
* A FAT32 microSD card, a USB-C cable that carries data, and a Linux or macOS computer with Python 3.9 or newer.

## Steps

Unpack the gimbal package and run the `a8_update.py` commands in its folder, where `manifest.json` is. Each run
leaves a log file there, without the unit's identifier.

1. **Check the gimbal package.** Nothing is connected. On a Mac use `shasum -a 256 -c` for the first line.

   ```sh
   sha256sum -c SHA256SUMS
   python3 tools/a8_update.py check . --allow-diagnostic
   python3 tools/a8_update.py check STOCK_FILE
   ```

   Expect `OK` for every file, then `All file checks passed` twice. If not, get that file again.
   * `motors disabled`: this is the bench package. Nothing is wrong with it. **Leave this list now** and
     follow [first-bench-test.md](first-bench-test.md) from its first step to its last.
   * `motors enabled`: go on with step 2.

2. **Get the camera's card file.** There is no download yet. Build it on an x86-64 computer with Debian or
   Ubuntu, in a clone of this project. The first command installs what is missing, such as `mkfs.jffs2` from
   the package `mtd-utils`. Choose a version such as `v0.1.0`. Without one the camera reports 0.0.0, and
   ArduPilot ignores it.

   ```sh
   python3 tools/install_build_environment.py --targets a8
   make a8 MT11_VERSION=vX.Y.Z
   ```

   Expect `build/A8_FW_ArduPilot_vX.Y.Z_....bin`.

3. **Install the camera firmware.** Copy that file to the top folder of the card, as the only firmware file
   there, and name it exactly `SIYI_4K_MINI_UpgradeSD.bin`. Compare the checksums of the copy and the original.
   Put the card into the camera while it is off. Switch it on and leave the power on.

4. **Check the camera.** Open `http://192.168.144.25/` (user `admin`, password `ardupilot`). Your computer needs
   an address such as 192.168.144.10. Expect your version on the Status page and a picture on the Live page. The
   card file deletes itself. The gimbal still runs stock and should stabilize. If not, go back to stock.

5. **Connect the gimbal.** Disarm, remove the propellers and hold the camera, since it will go limp. Connect
   power first, then USB. Unplug any other A8 mini.

   ```sh
   python3 tools/a8_update.py identify
   python3 tools/a8_update.py install . --stock STOCK_FILE
   ```

   Expect `Found: A8 mini, stock ...`, then `Dry run. Nothing was written.`

6. **Install.** Type the line that the tool shows. Expect a rising percentage. Do not unplug anything.

   ```sh
   python3 tools/a8_update.py install . --stock STOCK_FILE --write
   ```

7. **Restart when it says `DO THIS NOW`.** Unplug USB **and** power, wait 5 seconds, connect power, then USB in
   the same socket. You have five minutes. Expect `SUCCESS`. After any other ending, do what `NEXT` says.

8. **Test the motors on a bench** before any flight. `SUCCESS` does not show that they are safe.

## Go back to stock

The gimbal first, then the camera.

1. Connect as in step 5 and run this, then follow step 7. Expect `SUCCESS. The gimbal runs stock`.

   ```sh
   python3 tools/a8_update.py restore STOCK_FILE --write
   ```

2. Put SIYI's card file for camera v0.3.7 on the card as `SIYI_4K_MINI_UpgradeSD.bin` and switch the camera on,
   as in step 3.

The tool never writes to the calibration pages. Our settings stay in the gimbal, where stock does not use them.

## If something goes wrong

A failure prints `STOPPED` (why), `STATE` (how the gimbal is now) and `NEXT` (what to do).

| Exit status | The gimbal |
| ---: | --- |
| 2 | Not changed |
| 3 | Waits in its factory loader, or was asked to go there. Limp, not damaged |
| 4 | Written or nearly written, but not confirmed. Do not fly |

* **Too slow with the restart in step 7?** Restart it now and run `identify`. If it shows your version and
  `HEALTHY` (health 1, faults 0x00000000), the installation worked.
* **The power was cut during a transfer.** That is allowed at any time. The loader then waits for a new
  transfer. Run the same command again *(simulation only)*. Always do the restarts that the tool asks for, and
  never exchange gimbals or use another tool in between: a transfer without them can leave a gimbal that only
  SWD can repair.
* **USB finds nothing** after two restarts and a second cable, with our gimbal firmware installed: switch the
  power on for two seconds and off again, **33 times in a row**. Do not stop early to look, since a longer start
  can begin the count again. Then run `identify`. It should find the factory loader, and `restore` works.
  *(simulation only)* Only if it still finds nothing is the SWD probe needed.
* **`No permission`**: on Linux, add yourself to the group in the message and log in again. **`Another program
  is using`**: close other serial programs, wait a minute and try again.
* **Limp, with our gimbal firmware and another camera firmware**: the motors stay off until the camera knows
  this gimbal firmware. Do steps 2 to 4.
