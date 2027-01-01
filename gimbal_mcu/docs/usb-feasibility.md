# A8 mini USB installation feasibility (task 9: USB-01 … USB-03)

Offline, read-only study of whether a stock SIYI A8 mini can receive a gimbal
MCU image and a Linux camera image over USB, and how to recover. No device was
touched and no vendor executable was run. Evidence is the recovered loader
0.2.1 / application 0.4.9 C (`firmware/recovered-c/`), the saved 512 KiB board
image and vendor 0.4.12 package, the board notes in
`gimble-evidence/.../claude-board/board.md`, the extracted camera SD image, and
SIYI's public pages. Simulation results come from `firmware/renode/` and from
the model in `../tools/`.

**Superseded in part on 2027-01-02.** microSD is now the primary route for the camera, and
the gimbal MCU still needs USB. See section 8 of `docs/gimbal-mcu.md`.

**Release status: BLOCKED.** See "What stays blocked".

## USB-01 — identities and loader protocol

**Connector owner.** The external USB Type-C belongs to the **gimbal MCU**
(N32G4FR), not the Linux camera SoC. Both the factory loader and the stock
application enumerate it as an ST virtual COM port and run the "pc link"
protocol on it (`board.md` port table; application `n32_usb_vcp_interface.c`).

**USB descriptors** (device descriptor bytes found in both the loader region
and the app image, offsets 0x2efe / 0x3d9b0 of the 512 KiB capture):
`12 01 00 02 02 00 00 40 83 04 40 57 00 02 01 02 03 01` → USB 2.00, class 02
(CDC), **VID 0x0483 (STMicroelectronics), PID 0x5740, bcdDevice 0x0200**; the
config descriptor is a standard CDC-ACM pair (notify EP 0x82, bulk 0x03 OUT /
0x81 IN, 64-byte). This is the generic ST VCP identity — which matches the
forum report that the Windows "msgerror3"/0% hang is cured by forcing a generic
serial driver.

Whether the identity is *identical* in normal vs. update mode, and how the port
re-enumerates across the loader/app jump, **cannot be read from the image** —
the descriptor strings are the same but enumeration timing/reconnect is a
hardware behaviour. Recorded as an assumption, not evidence.

**"pc link" loader framing** (parser `FUN_080026bc` at 0x080026bc, confirmed by
driving the handlers in Unicorn):

```
AA 00 02 <len> 55 00 00 <src=D0> <dev=2E> F0 <cmd> <payload...> 66
```

`<len>` counts payload bytes after `<cmd>`. The loader answers only frames
addressed to device **0x2E** with source marker 0xD0. Three update messages:

| msg | cmd | handler | payload | ack status |
| --- | --- | --- | --- | --- |
| begin | 0x20 | `FUN_08002d14` | u32 image size (LE) | 0x01 accept / 0xF3 too big |
| data | 0x23 | `FUN_08002b8a` | u16 block no + ≤128 data | 0x01 ok / 0x03 dup / 0xFF seq / 0xFD marker |
| finish | 0x26 | `FUN_08002c2c` | u32 size + u32 byte-sum | 0x01 ok / 0xF6 length / 0xF9 sum / 0xFD marker |

- **Size window:** 516 … 499712 (0x7A000) bytes; begin bounds it.
- **Marker:** bytes `2E 73` (LE 0x732e) at image offset 0x200, checked on data
  block 4 and again at finish.
- **Block count:** not bounded by the loader. Extra blocks erase the saved pages.
- **Link address:** application is programmed at **0x08003800**; vector[0]=SP,
  vector[1]=reset.
- **Checksum:** a plain 32-bit sum of all image bytes, sent at finish and
  recomputed from flash; it is verified but **not stored**.
- **Commit:** on a good finish the loader writes the ready word **0x55AA55AA**
  to 0x0807F800; only then does a cold boot jump to the new application.

The host tool in `../tools/` builds exactly these frames and applies all four
checks (marker, size, link address, vector table) **before** the first write.
The genuine vendor 0.4.12 image passes the validator.

## USB-02 — route to each destination

**Gimbal MCU:** direct, over the Type-C VCP using the loader protocol above.
Documented host is SIYI PC Assistant → "Upload"/"Gimbal", "Select File",
"Upgrade" to 100% (manual v1.5 p.88–89); same process for gimbal and zoom MCU.

**Camera (Linux) image — how the first image reaches stock Linux without a
preinstalled agent:** two stock mechanisms exist, neither of which is the
external USB port:

1. **microSD + U-Boot.** U-Boot reads `SIYI_4K_MINI_UpgradeSD.bin` from the
   FAT card root and flashes the SPI-NOR partitions (`upgrade_script.txt`;
   `rcS` deletes the file afterwards). This is SIYI's documented camera path
   ("save the .bin to the SD root, restart, wait 3–5 min", manual p.91).
2. **Network upgrade daemon.** `/bootconfig/upgrade` (started by `rcS`) runs a
   **UDP server on port 37261** that receives camera firmware into
   `/tmp/a8mini_app_net_upgrade.bin` and `dd`s it to `/dev/mtdblock4`, then
   reboots (`camera_sdk_start/finish_transfer_action`, `Upgrade_Camera`,
   `Cmd_dd_Update` in the extracted `customer/bin/cardv` and the `upgrade`
   ELF). It checks a device/firmware id before accepting.

The MCU application also **relays** "pc link" frames whose destination is the
camera (device **0x2C**) onto the camera UART (UART5). In the model, a
USB frame addressed to 0x2C is re-emitted verbatim on UART5. So a camera
firmware transaction *can* ride USB→MCU→UART5→camera, where the camera side
reassembles and `dd`s the image. But this is a frame relay, **not** a bulk
file-forwarding path in the MCU, and SIYI's published camera route is the SD
card. Accepted format/size limits and install order for the camera image over
USB are not established from the image alone.

**Version pairing** (SIYI update log PDF, 2026-09-30): gimbal 0.4.12 ↔ camera
0.3.8; 0.4.9 ↔ 0.3.7; 0.4.8 ↔ 0.3.6. The package documents the 0.3.7 / 0.4.9
pair as the starting point; treat pairs outside the log as unverified.

## USB-03 — recovery after each partial update

**Gimbal MCU.**
- begin rejected, or any data/finish failure → ready word never written →
  cold boot stays in the loader recovery loop (`FUN_08002820`); the host
  re-runs the transfer. Reproduced in `firmware/renode` (reject cases) and in
  the model's disconnect tests.
- interruption during data/erase → simulated host restore of the board's
  original bytes returns all 512 KiB (`firmware/renode` entry/cut cases).
- **Application that fails to start after a committed install → UNPROVEN.**
  `board.md`: once the ready word is set the loader jumps to the app; a crash
  *before* the app can erase the flag leaves no automatic route back to the
  loader — only SWD, or the app's own 0x2E update command. The twenty simulated
  early-failure runs retried the *same* installed version; no automatic
  fallback was demonstrated.

**Camera (Linux).** Recovery is robust because only the customer partition is
rewritten: U-Boot pre-fills its buffer with 0xFF, so a short read leaves empty
JFFS2 rather than garbage; a failed flash boots the vendor rootfs with telnet +
Ethernet (192.168.144.25) and no app, and the SD update is simply repeated.
Rollback = write the vendor v0.3.7 SD image, or `dd` the customer partition over
telnet with `/customer` unmounted (`packaging/a8/README.md`). None of this is
reachable over the external USB connector.

**Is any Linux route reachable over USB? No.** The camera SoC's only USB is an
internal gadget (`customer/gadget/udc-*.sh`: `usb_f_mass_storage` / UVC,
"Carcam", VID 0x0525 PID 0xA4A5) plus host EHCI for the SD/Wi-Fi. There is no
`g_ether`/RNDIS/CDC-ECM gadget, so the telnet/UDP/HTTP daemons answer only over
Ethernet, never over the Type-C port. The AP web upload route (`web/README.md`,
boa/`a8-web` on port 80) is likewise Ethernet-only.

## Manufacturer documents (links)

- Type-C is "only used for firmware upgrades and parameter adjustment" — SIYI
  A8 mini FAQ Q14/Q15, <https://www.siyi.biz/en/product/tri-axis-single-camera-gimbal/a8-mini/faq/>
- Gimbal must be powered before a Type-C upgrade — same FAQ, and manual v1.5
  p.88–89, <https://www.manualslib.com/manual/3251738/Siyi-A8-Mini.html?page=88>
- Camera firmware via microSD root .bin, restart, wait 3–5 min — manual p.91,
  <https://www.manualslib.com/manual/3251738/Siyi-A8-Mini.html?page=91>
- Downloads (Firmware Pack v0.4.12 2026-10-08, update-log PDF, manual v1.10
  2026-06-15, SIYI Assistant v1.4.9) —
  <https://www.siyi.biz/en/product/tri-axis-single-camera-gimbal/a8-mini/download/>.
  The download server returned HTTP 403 to automated fetches, so publisher
  authenticity of the local archive is not independently confirmed offline.
- **Downgrades:** no official statement found. Forum reports (ArduPilot A8 mini
  thread) say downgrading works like upgrading, but this is user anecdote and
  unverified — <https://discuss.ardupilot.org/t/siyi-a8-mini-4k-ai-mini-zoom-gimbal-camera-ai-identify-tracking-4k-1-1-7-inch-8mp-sony-sensor-6x-zoom/92133>

## What stays blocked (and by which missing capability)

1. **No transport.** The tool has only `NullTransport`; there is no serial/USB
   link and no device contact. Blocker: an authorized bench unit plus a
   verified transport implementation.
2. **MCU recovery after a committed-but-failing application is unproven.**
   Blocker: hardware evidence that the loader can be re-entered without SWD
   after the ready word is set (or a safer ready-word ordering, proposed but
   untested in `board.md`).
3. **USB identity/reconnect across the loader↔app jump is an assumption.**
   Blocker: capturing normal- and update-mode enumeration on the exact board
   revision.
4. **Camera image over USB is a relay inference, not a demonstrated route;**
   SIYI's documented camera path is microSD. Blocker: a captured USB→camera
   upgrade transaction with its accepted format, size limit and ordering.

Until 1–4 are resolved the release is blocked and
`gimbal-mcu-usb-capability-test` returns "blocked" (nonzero).
