# Independent review of the A8 port at 0aa1e2d

Offline only. Reproducers: `~/gimble/.venv/bin/python -B gimbal_mcu/boards/siyi_a8/tests/review.py [name]`.
Product code was not changed. Line numbers are at 0aa1e2d.

## Defects

Each fails in the emulator under the stated injected condition. None was seen in an undisturbed run.

1. **High consequence, needs a flash fault. A mark word that stays blank switches the boot guard off for good.**
   `boot_guard.cpp:64-75` retries the same word, and line 155 erases only when the page is full. Every later start
   then goes unrecorded: 40 crashes, or 40 short starts without USB entry, never reach the loader. Only SWD recovers
   a crashing image. Cases `blank-mark-word-crashes`, `blank-mark-word-no-usb`.
2. **High on the bench build. One extra byte in the SPI receiver shifts every later reading, still marked valid.**
   Only an abort flushes the receiver (`sensors.cpp:214-226`). After a new request the motors drove on counts
   (3, 2052, 5) for true (1000, 1200, 1400). `motor.cpp:129` looks at the encoder flags only. The test inserts the
   byte. Whether an aborted transfer leaves one is a hardware question. Case `stale-spi-byte`.
3. **Medium. The tick can interrupt the sensor interrupt and leave two chips selected.** `sensors.cpp:62-80` and
   `265-272` against `211-229`. This happened at 76 of 876 injected instants: IMU and one encoder selected together.
   It needs a transfer chain almost one tick late. Case `tick-preempts-sensor-interrupt`.
4. **Medium. A refused loader entry leaves interrupts masked.** `boot_guard.cpp:187` masks and never restores, so
   `request_loader()` returning FLASH (`integration.cpp:118-120`) ends in a watchdog reset. Case `refused-loader-entry`.
5. **Low, heater build only. A sensor read that completes between `main.cpp:152` and the copy at line 51 looks newer
   than now**, and `heater_control.cpp` turns the heater off for 5 s. The window is about 35 instructions, 50 times a
   second. Case `heater-sample-newer-than-now`.

Found by reading only: no debug freeze setup, so a debugger halt holds the last vector until the watchdog acts, or
indefinitely if the debugger freezes the watchdog. No clock failure detection is enabled, so if the core clock stops, the PWM
pins may stay at a fixed level until the watchdog resets.

## Found sound, within the emulator

* Commutation derived again from motor.md: axis, phase order, direction and size agree within 1.00 count
  (9 demands, every 7th count).
* Motor timer registers, prescaler, period and PWM mode end as in stock. Stock starts at compare 36, the port at 600.
* By reading, one function writes the nine compares, and the tick and control race ends off.
* By reading, flash writes go only to 0x0807D000 and 0x0807F800. The page layout does not overlap calibration.
* Final clock, wait state, ADC clock and SPI run values equal stock. USART3 divides by 313, stock by 312.
* Stock writes 1 to 0x4000700C and the port does not, but the loader does so first.
* 64-bit time reads and the ADC frame copy, by reading.

Of the existing suite, `motor-config`, `guard-minimal` and `update-request` were run here unmodified and passed. The full
suite was not run as one check.

## Mutations

24 caught, 51 not caught, 5 pending. **The unmutated control job was still pending**, with no failure
reported except `usb-capability`, which cannot run in the job and was left out with `stack-margin` and
`blocked-is-not-passed`. Mutants with 23 or 27 cases ran a reduced set without the guard, USB, power-cut and
motor-equal cases, so "not caught" is weaker there. Serial cases ran only for UART mutants. Some survivors are
harmless or redundant: `guard-first-crash-counts-now` is equivalent, and `late-sensor-motors-on` and
`motor-unhealthy-trip-gone` may cover for each other. The rest were not sorted. `review.py registers-as-stock`, added
here, reads the clock, SPI and priority settings, but was not run against the mutants.

Pending: uart-restart-keeps-queue, uart-errors-not-cleared, uart-tx-stuck-unseen, uart-read-index-kept, uart-not-stopped-when-failed, baseline. Cluster groups `a8-port-review-mutations-shorter` and `a8-port-review-mutations-rerun`.

Caught: guard-any-identity-own (good-image-after-failures), guard-first-crash-counts-scan (dips-and-crashes-1), guard-reset-though-refused (flash-refuses), guard-cleared-causes-ignored (reset-in-flight), guard-wait-four-times-longer (flash-refuses), guard-no-verify (flash-refuses), guard-healthy-after-half-second (reset-in-flight), start-watchdog-not-started (late-transfers), fault-stack-check-off (injected-faults), fault-not-recorded (reset-in-flight), motor-clock-trip-gone (no-crystal), motor-adc-age-ignored (service-faults), late-sensor-no-control (stalls), main-stall-unseen (stalls), sensor-stall-unseen (stalls), sensor-power-repair-gone (imu-faults), sensor-power-ignored (imu-faults), uart-stuck-never (serial-faults-external), uart-overrun-alone-is-stuck (serial-faults-external), uart-ring-overrun-unseen (serial-and-adc), uart-ring-overrun-not-skipped (serial-and-adc), uart-tx-chunk-overwritten (serial-faults-external), uart-no-backoff (host-logic), uart-wrong-baud (no-crystal).

| Not caught | Place | Original | Changed to | Cases run |
| --- | --- | --- | --- | --- |
| guard-one-try | `boot_guard.cpp:66` | tries < 4 | tries < 1 | 79 |
| guard-gap-ignored | `boot_guard.cpp:101` | if (next != i) { | if (false) { | 79 |
| guard-first-crash-counts-now | `boot_guard.cpp:146` | crashed && scan.unfinished != 0 ? | crashed ? | 79 |
| guard-full-page-forgets-proof | `boot_guard.cpp:159` | (!proven \|\| append(next, MARK_HEALTHY)) && | (proven \|\| true) && | 79 |
| guard-no-overwrite-fallback | `boot_guard.cpp:196` | program(STATE_PAGE, 0, 0); | removed | 79 |
| guard-cookie-kept-into-loader | `boot_guard.cpp:199` | retained.cookie = 0; | removed | 79 |
| guard-watchdog-bit-ignored | `boot_guard.cpp:216` | causes == 0 \|\| (causes & RESET_BY_WATCHDOG) != 0 | causes == 0 | 79 |
| guard-ending-not-cleared | `boot_guard.cpp:221` | retained.ending = 0; | removed | 79 |
| guard-cookie-check-ignored | `boot_guard.cpp:217` | && retained.cookie_check == ~COOKIE | removed | 79 |
| guard-erase-while-driving | `boot_guard.cpp:236` | if (erase_allowed && | (void)erase_allowed; if ( | 79 |
| guard-healthy-always-appends | `boot_guard.cpp:235` | scan.unfinished == 0 \|\| append | append | 79 |
| guard-no-wait | `boot_guard.cpp:26` | i < 0x100000 | i < 1 | 79 |
| guard-reclaim-late | `boot_guard.h:36` | RECLAIM_BELOW = 32 | RECLAIM_BELOW = 1 | 79 |
| guard-loader-entry-unmasked | `boot_guard.cpp:187` | __asm volatile("cpsid i"); | removed | 79 |
| guard-page-overlap-linker | `siyi_a8.ld:5` | LENGTH = 486K | LENGTH = 488K | 79 |
| guard-flags-not-cleared | `boot_guard.cpp:39` | reg32(FLASH_STS) = FLASH_FLAGS; reg32(FLASH_CTRL) = FLASH_PROGRAM; | reg32(FLASH_CTRL) = FLASH_PROGRAM; | 79 |
| guard-low-supply-erases | `main.cpp:62` | adc.supply_v > 10.0f | adc.supply_v > 0.0f | 79 |
| start-reset-causes-kept | `startup.cpp:185` | reg32(RCC_RESET_FLAGS) = reg32(RCC_RESET_FLAGS) \| RESET_FLAGS_CLEAR; | removed | 79 |
| fault-entry-same-stack | `startup.cpp:123` | "mrs r5, ipsr\n" "ldr sp, =_fault_stack_top\n" | "mrs r5, ipsr\n" | 79 |
| fault-raise-same-stack | `startup.cpp:88` | "mov r6, #0\n" "ldr sp, =_fault_stack_top\n" | "mov r6, #0\n" | 79 |
| fault-frame-bounds | `startup.cpp:146` | address >= 0x20000000 && | true && | 79 |
| fault-no-carrier-wait | `startup.cpp:169` | i < 3000 | i < 1 | 79 |
| motor-no-look-after | `motor.cpp:257` | if (off_calls != off_before) { | if (false) { | 23 |
| motor-no-look-before | `motor.cpp:253` | if (off_calls == off_before) { | if (true) { | 23 |
| motor-off-not-tripped | `motor.cpp:185` | if (stage == Stage::ACTIVE) { stage = Stage::TRIPPED; } | removed | 23 |
| motor-unhealthy-trip-gone | `motor.cpp:125` | trips \|= TRIP_UNHEALTHY; | trips \|= 0; | 23 |
| late-sensor-motors-on | `main.cpp:88` | motor_off(); reg32(SCB_ICSR) | reg32(SCB_ICSR) | 79 |
| frame-copy-unmasked | `main.cpp:43` | const uint32_t mask = mask_shared(); | const uint32_t mask = 0; | 79 |
| mask-too-weak | `board.h:72` | "r"(0x40) | "r"(0x80) | 79 |
| tick-lowest-priority | `clock.cpp:72` | (0x00U << 24) | (0xC0U << 24) | 23 |
| control-highest-priority | `clock.cpp:72` | (0xC0U << 16) | (0x00U << 16) | 79 |
| sensor-irq-priority-zero | `sensors.cpp:207` | = 0x40; reg32(NVIC | = 0x00; reg32(NVIC | 23 |
| sensor-abort-keeps-dma | `sensors.cpp:217` | reg32(RX + DMA_CTRL) = 0; reg32(TX + DMA_CTRL) = 0; reg32(DMA1 | reg32(DMA1 | 23 |
| sensor-abort-keeps-select | `sensors.cpp:220` | dma_flags(5); deselect_all(); | dma_flags(5); | 23 |
| sensor-abort-keeps-spi | `sensors.cpp:221` | reg32(SPI2_CTRL1) = SPI_RUN & ~0x40U; reg32(SPI2_CTRL1) = SPI_RUN; reg_touch(SPI2_DAT); | removed | 23 |
| sensor-abort-no-flush | `sensors.cpp:223` | reg_touch(SPI2_DAT); timeouts | timeouts | 23 |
| sensor-irq-count-unchecked | `sensors.cpp:263` | active == IDLE \|\| reg32(RX + DMA_COUNT) != 0 | active == IDLE | 23 |
| sensor-irq-flags-kept | `sensors.cpp:262` | { reg32(DMA1 + DMA_CLEAR) = dma_flags(4) \| dma_flags(5); | { | 23 |
| sensor-stuck-limit-200 | `sensors.cpp:27` | STUCK_LIMIT = 20; | STUCK_LIMIT = 200; | 23 |
| time-rollover-unchecked | `clock.cpp:97` | if ((reg32(SCB_ICSR) & (1U << 26)) != 0) { | if (false) { | 23 |
| time-no-retry | `clock.cpp:101` | while (seen != ticks); | while (seen != seen + 0 * ticks); | 23 |
| clock-no-wait-states | `registers.h:63` | FLASH_AC_144MHZ = 0x94 | FLASH_AC_144MHZ = 0x90 | 79 |
| clock-apb1-too-fast | `registers.h:53` | 0x08052500 | 0x08052400 | 79 |
| clock-adc-divider | `registers.h:54` | 0x00023804 | 0x00023800 | 79 |
| spi-fastest-divider | `registers.h:92` | SPI_RUN = 0x347 | SPI_RUN = 0x367 | 23 |
| uart-control1-unchecked | `uart.cpp:103` | reg32(hw.base + UART_CTRL1) != CONTROL_1 \|\| | removed | 27 |
| uart-control3-unchecked | `uart.cpp:103` | \|\| reg32(hw.base + UART_CTRL3) != CONTROL_3 | removed | 27 |
| uart-stopped-still-reads | `uart.cpp:173` | if (port.stopped) { return 0; } | removed | 83 |
| adc-frame-unmasked | `adc.cpp:112` | const uint32_t mask = mask_shared(); | const uint32_t mask = 0; | 79 |
| heater-kill-keeps-compare | `heater_output.cpp:56` | reg32(TIM4 + TIM_CC1) = HEATER_OFF; reg32(GPIOB | reg32(GPIOB | 79 |
| heater-kill-not-permanent | `heater_output.cpp:54` | killed = true; | removed | 79 |

## Only hardware can settle

* SPI2 DMA transmits from flash (`sensors.cpp:33-36`). No stock DMA source in flash was seen during startup. If it
  fails, sensors stall and the guard enters the loader after repeated crashes.
* What SPI disable in mid-byte leaves behind, and what channel writes do while DMA is enabled.
* Reading and reprogramming half-programmed words, any flash ECC, and overwriting the ready word with 0.
* Page erase time against the 66 ms watchdog worst case, reset cause bits, retained RAM, crystal and LSI accuracy.
* Interrupt priorities in silicon: the emulator has them fixed and ignores the registers.
* PA9 polarity, driver state with floating pins, electrical zero, winding order, supply.

## Not checked

Updater and loader protocol tools, portable controller, a USB driver, repeated power cuts in one sequence, the UART
receive window on the 8 MHz fallback.
