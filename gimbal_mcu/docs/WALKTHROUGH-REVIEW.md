# Walkthrough review of the first installation

Reviewed: commit 3ed9346, `install.md`, `first-bench-test.md`, the tools and the package with build
`bf4e1c56af52`. The review followed the text as an owner would, then went wrong on purpose. Everything ran in
simulation. Nothing here has touched a gimbal.

Run again: `make -f tools/dev.mk gimbal-mcu-bench-package`, then
`A8_MCU_IMAGE=... A8_JOBS=3 python3 gimbal_mcu/tools/test_a8_walkthrough.py` with Unicorn 2. Cases named
`finding-*` pass while the problem is still there.

**No path through the tool to a unit that only SWD can recover was found** at the moments listed under
"What worked". The findings below are about the package and the text.

## High

**H1. The package contains calibration of the captured unit.** `source.tar.gz` holds the three encoder neutral
counts of calibration page 0x0807E000 in `sim/gimbal_plant.h:69`, `review/rig.h:31`,
`tests/stabiliser_fixture.cpp:19` and `boards/siyi_a8/tests/whole_path.py:27`. They are not defaults: neither
stock image contains them. `LICENSES.txt` says "no data from any gimbal". The test in `bench_suite.py:60`
looks for binary runs of 12 bytes, so it cannot see numbers in text. The first commit with them is also in
`origin/gimbal-mcu` and `origin/master`.
Change: use made-up neutrals, search the package for calibration values as text too, and build again. The
owner must decide about the history that is already pushed.

**H2. `install.md` step 1 fails with the only package that exists.** `check PACKAGE` refuses a motor-locked
package (exit 2). The step says "If not, download the file again. Do not continue." A new download fails the
same way. The explanation comes 50 lines later. The package contains this file, so an owner may well open it first.
Wording, at the top: "There is no release package yet. The package with `motors-locked` in its name is for a
bench only. Stop here and follow first-bench-test.md." In step 1: "If it says `motors are locked`, the
file is not damaged. Use first-bench-test.md."

**H3. "Camera first" cannot be followed.** `install.md:10` gives no file, file name, link or version, and the
package does not contain the camera half or say so. An owner must find `packaging/release/A8.md` alone. Missing:
* The card file is `SIYI_4K_MINI_UpgradeSD.bin`, alone in the top folder of a FAT32 card.
* To build it, a version must be chosen: `make a8 MT11_VERSION=vX.Y.Z`. Only the main README says so.
  ArduPilot ignores a camera that reports 0.0.0.
* The build needs `mkfs.jffs2` (Debian package `mtd-utils`). Only a Makefile comment and the error
  `Missing build tool: mkfs.jffs2` say so. In a fresh checkout `make a8` stops even earlier:
  `Build environment is not configured in this checkout`.
* The way back for the camera: the SIYI v0.3.7 card image, described in `packaging/a8/README.md`.
* `A8.md` demands gimbal 0.4.9 and camera v0.3.7. `install.md` also accepts gimbal 0.4.12, which SIYI ships with
  camera v0.3.8. An owner of that pair is told by one text to go back first, and by the other that all is well.

Wording for "Order": "1. Camera first, from microSD: follow packaging/release/A8.md. Check the version on
its Status page before you go on. To build the card file yourself: install mtd-utils, run
`python3 tools/install_build_environment.py --targets a8`, then `make a8 MT11_VERSION=vX.Y.Z` with a version
that you choose, and copy the result to the card as SIYI_4K_MINI_UpgradeSD.bin." State which stock pairs are
supported, in both texts.

## Medium

**M1. "9 times, or 33 times if SUCCESS was ever shown" can be wrong.** What counts is whether the image recorded
a USB reply, not whether `SUCCESS` was shown. An owner who restarts too late gets `STOPPED`, follows `NEXT`,
runs `identify`, and that reply makes the record after 5 seconds. From then on 33 starts are needed.
After 9 the text says that only SWD helps, which is false. Places: `install.md:80` and the last bullet,
`first-bench-test.md` "Stop if", and `STATES["written"]` in `a8_update.py`.
Wording: "Switch the power on for two seconds and off again, 9 times, then run `identify`. If nothing is
found, go on to 33 times in total. Only then is an SWD probe needed."

**M2. After a late restart nothing says whether the installation is good.** The tool stops with exit 4 after five
minutes. `identify` then prints `health 1, faults 0x00000000` and no verdict. The owner can only guess,
restore stock or install again.
Change: let `identify` say "healthy" or what is wrong. Wording for `NEXT`: "If identify shows the new
version, health 1 and faults 0x00000000, the installation worked."

**M3. The two texts disagree about the SWD backup.** `first-bench-test.md` says to stop without a full SWD
backup and a probe. `install.md` "What you need" mentions neither. Use the same rule in both while nobody has
tried USB recovery on a gimbal.

**M4. Commands that do not work as printed.** `NEXT` says `Run: a8_update.py identify`. In the package
folder that gives "command not found"; it is `python3 tools/a8_update.py identify`. `install.md:28` says to work
in `gimbal_mcu/tools`, a folder that the package does not have.

## Low

* **L1. Nothing appears through a pipe.** With `| tee file`, Python holds back the output, so `DO THIS NOW`
  appears only after the time has run out. Flush each line (`Console.say`).
* **L2. The zip has no top folder.** It unpacks 10 entries into the current folder. Say "unpack it
  in a new, empty folder", or add a folder.
* **L3. Where does the stock image come from?** SIYI's firmware pack is refused as `larger than any valid file of
  this kind`. Say: "Unpack SIYI's pack and use the file named `A8 mini Gimbal Firmware ... .bin`."
* **L4. `a8_status.py` prints `STOPPED` without `NEXT`**, while the bench text says to do what `NEXT` says.
* **L5. A USB cable pulled during a transfer** prints only "Looking for the same gimbal". After 30 seconds the
  run ends. Say "Plug USB back into the same socket."
* **L6. `check` does not test the tools in the package**, only the image. Only `sha256sum -c SHA256SUMS` does, and
  `install.md` does not mention it.
* **L7. "Cut the power at once" if a motor moves, but "do not touch the cables" while writing.** Say which
  wins: cutting the power is allowed at any time, as the loader then waits for a new transfer *(simulation only)*.
* **L8. The bench text never says which camera firmware may be installed**, until step 7 expects this
  project's application.
* **L9. `STATE` can name the loader too early.** If USB goes away just as the restart is requested and does not return,
  the tool says the gimbal waits in its loader, while it may still run its old firmware. `NEXT` is still right.

## What worked

| Tried | Result |
| --- | --- |
| Bench steps 1 to 7 and 9 with the built image, as processes on pseudo-terminals | As written |
| USB pulled, power cut, program stopped, 4 hours of sleep, or a unit that stays away, at 12 points of install and of restore | Every state recovered by the same command and by `restore` |
| Power cut at each of the last 14 writes | The same |
| The danger state (ready word set over an image that is not complete) before every write of these runs | Never seen |
| Foreign bytes before every 50th write | Recovered |
| Ctrl-C, closed terminal, killed program, two runs, two gimbals, no permission, wrong answer | Correct `STATE`, then recovered |
| Restart skipped, or only USB pulled | Noticed |
| 13 wrong file commands, 41 damaged downloads | No wrong image accepted |
| Return to stock 0.4.9 | Calibration identical. With the built image only pages 0x0807C000 (settings) and 0x0807D000 (start marks) differ |
| Package | Motor-locked image. No unit identifier or personal path found |

## Numbers and claims

Confirmed in code or simulation: five minutes, 5 seconds to healthy, 8 and 32 counted starts (the loader comes at
the 9th and 33rd), three matching answers, the exit statuses, 100 samples, `0.0.1-diag-`, Python 3.9 grammar.
An existing test covers the limp gimbal with an old camera, for the image that can drive motors.

Not verified: `SUCCESS` within a minute in real time (the test allows 240 seconds, as emulation is slower),
running on a real Python 3.9 or on macOS, current, heat, sound, LED, `supply_v`, the clock ratio, and ten
restarts in a row. The camera package was not built here: the toolchain and `mkfs.jffs2` are missing.
Only hardware can show real USB enumeration and timing, a power cut during a page erase, what the motor drivers do with
floating inputs, and whether two seconds of power are enough for a start to count.
