# Independent review of the combined A8 image at 3ed9346

Emulation only. Run `~/gimble/.venv/bin/python -B gimbal_mcu/boards/siyi_a8/tests/review2.py [name]`.
Product code was not changed. Line numbers are at 3ed9346. A failing case reproduces a defect.

## Defects

None energises a motor in the locked image. Only 4 and 5 can occur in it.

1. **Medium, flight rules. One motion request during an idle sensor fault makes the fault permanent.**
   `control.cpp:120` keeps `arm_wanted` until READY, without an expiry. Line 95 clears an idle fault every second.
   The core then passes CHECKS in one step, before the sensor guard has judged again, and arms on dead encoders. The
   drive gate trips at once, so nothing is driven. But `worked` (line 90) is now set, so the fault stays after the
   sensors are back, until the camera sends DISARM. The README says such a fault clears by itself. Without a request
   it does. Case `old-motion-arms-later`.
2. **Low, flight rules. Traffic alone arms the motors after a reset.** `control.cpp:120` lets KEEP_ALIVE and HOLD arm
   unless a disarm came first. A settings read from the camera is enough. The README says "when somebody commands
   motion". Case `keep-alive-arms`.
3. **Low, debugger only. A FIXED request during a save drives motors while flash is written.** `control_reserve()` holds
   back the controller only, and `settings_flash.cpp:163` looks once. Case `fixed-request-during-save`.
4. **Low. A settings page that no longer erases stops all saving.** `settings_flash.cpp:147-157` moves to the other page
   without checking the erase, although the page in use has free slots, or never tries the other page. It erases again at
   every start. Saving answers STORAGE and the old values stay. Case `stuck-settings-page`.
5. **Low, hostile record only. After record number 0xFFFFFFFE a confirmed save is lost.** The next number equals blank
   flash (`settings_flash.cpp:106`, 129). Case `last-record-number`.

## Suspicions that were wrong

* The guard can erase its page just after arming, because `main.cpp:245` looks once. This was reached, but the
  stabiliser holds 0 V for 500 ms after arming, so no winding had a voltage. Nothing in the board code enforces that.
* Arming with a dead IMU reaches ACTIVE for 50 to 250 ms. The same hold keeps the output at 0 V until the guard faults.
* The DISARM reply can use a status up to 1 ms old. An ACTIVE one only delays it, and it follows the stop.
* STATUS did not grow. It is still 44 bytes, and the new fields are in the separate message `6B/64`.

## Only hardware can settle

Flash stall times and failed erases, lazy FPU stacking (the model saves all FPU registers itself), cycle timing, driver behaviour
at 0 V and with floating pins, and everything listed in REVIEW.md.

## Not checked

USB traffic through the real driver during control and saves (loader entry was forced at USB priority in the locked
build), interrupts at every single instruction (pieces of 20 to 100 were used), heater, and the camera application beyond its own link test.
