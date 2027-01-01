# MT11 administrative web service

`mt11-web` is a small static AArch64 HTTP server for the MT11 camera. It does
not require Python or additional target libraries.

The header uses the official ArduPilot logo. Selecting it returns to the top
of the main status page.

Features:

- a login page with browser sessions, HTTP Basic authentication for scripted
  clients, and a user interface in English, Simplified Chinese or Japanese;
- live process, memory, storage, network and uptime status, with a button to
  synchronize the camera clock to the browser;
- firmware version and six-character Git hash on the Status page, embedded
  at build time using the same version/hash as package filenames; builds with
  tracked local modifications append `-dirty` to the hash;
- live SS928V100 on-die temperature using the vendor conversion formula and
  the average of its three hardware sensor channels;
- a Users tab for changing the `admin` password and adding or removing
  persistent SSH public keys without restarting Dropbear;
- a Sensors tab with 2 Hz LiDAR range, thermal extrema and CPU-temperature
  telemetry, authenticated shutter capture, and a recent-photo gallery;
- a Live tab which plays either encoded output directly in the browser's native
  video element and provides guarded pan, tilt, centre and zoom controls;
- a Debug tab showing camera output and refreshing every three seconds;
- an authenticated filesystem browser with inline image/video viewing,
  range-capable file downloads and media-directory navigation;
- permanent file and recursive-directory deletion restricted to canonical
  targets strictly beneath `/mnt`, with a separate confirmation page;
- a typed parameter page with codec/resolution menus, decoded imaging-path
  masks, ISP controls, network checks, thermal controls and calibration guards;
- an optional SupportProxy section for MAVLink and video forwarding, signing
  and publishing credentials, stream names and ports; see
  [SupportProxy configuration](../camera_app/README.md#supportproxy);
- independent primary/secondary IPv4 addresses and a default gateway under
  Parameters → Network, applied on app restart with validation and reconnect
  guidance; see [Camera IP configuration](../camera_app/README.md#camera-ip-configuration);
- off-by-default network packet capture on every camera, including A8, with
  live start/stop, status and Wireshark PCAP downloads under Parameters → Network;
  see [Network packet capture](../camera_app/README.md#network-packet-capture);
- raw editing of the AP CameraGimbal configuration, with syntax validation,
  atomic saves and a backup;
- restart of AP CameraGimbal while the web service remains available for recovery;
- streamed, atomic upload of reviewed `MT11_FW_*.bin` packages to the microSD
  card for the vendor automatic updater; and
- camera reboot with explicit confirmation.

All routes except the login page and its small script require
authentication. The username is `admin`; the password is the trimmed contents
of `/app/web.pass`, reread for every request. The password file should be
mode 0600. A per-process random CSRF token protects all state-changing
requests; the only exception is the language preference, which
`/login?lang=` may also set on a GET.

Browsers are sent to `/login`, an HTML form with the username, the password
and a language selector. The page tells first-time users that the username is
`admin` and the password is `ardupilot` unless it was changed on the Users
page, and where the password file lives. A successful login stores a random
256-bit token in a small session file in RAM (`/run/mt11-web-sessions`,
owned by the service with mode 0600 and flock-protected because every request
runs in its own forked worker; sessions last 24 hours on the monotonic clock
of the boot that created them, so a clock change cannot log anyone out) and
sets it as an `HttpOnly; SameSite=Strict` cookie. **Log out** in the nav
removes the session on the camera; it cannot clear HTTP Basic credentials a
browser has cached. Requests that carry an `Authorization` header are still
judged by HTTP Basic exactly as before, so `curl`, scripts and the tests keep
working, and a failed Basic attempt on a protected route always gets the 401
challenge (`/login` itself judges the posted form instead); unauthenticated
requests that do not accept HTML get the same 401 rather than a redirect.
Browsers that omit the `Origin` header are not protected against login CSRF;
scripted clients should use Basic authentication rather than the form. Sessions
created before this version of the service are not recognised and need one
new login. The login form uses its own per-process token so the
unauthenticated page never exposes the CSRF token of the authenticated
actions, refuses posts whose `Origin` is another site, and delays a failed
login by half a second (this is not a rate limit). Passwords and session
cookies travel in clear text on this HTTP-only service; the cookie flags do
not protect against interception on the network.

The interface is available in English, Simplified Chinese and Japanese. The
language comes from the `lang` cookie, otherwise from the browser's
`Accept-Language`, and defaults to English; it can be chosen on the login
page or from the selector in the nav of every page. All user-visible text of
both the MT11 and A8 builds is translated, including parameter labels and
help, notices, error replies and the text in the page scripts. Technical
identifiers such as parameter keys, paths, ports and codec names, and the
captured application output on the Debug page, stay as they are. The strings
live in `APC_Translations.h`, indexed by a string id with one column per
language.

Changing language preserves the current parameter tab and file/directory path.
The browser asks before discarding edited forms, including login credentials;
credentials and form contents are not copied into browser storage. Live view
retains the selected stream and command-rate preference for the browser tab,
and reads the camera's current zoom rather than resetting its display to 1×.

The service deliberately implements HTTP rather than TLS. It is intended only
for the MT11's isolated management network.

## Native live video

The ArduPilot camera app feeds its existing encoded H.264 or H.265 access
units to a small in-process fragmented-MP4 writer. Its private TCP service is
bound only to `127.0.0.1:8555` by default. For Z1-Mini, setting
`CAMERA_APP_RTSP_PORT` in both the camera app and web server environments moves
the private service to that port plus one. It is neither an additional public camera port
nor an RTSP proxy. `mt11-web` authenticates `/live/video1.mp4` and
`/live/video2.mp4`, selects the corresponding private stream, and relays the
bytes without decoding or transcoding. The native `<video>` element consumes
that URL directly; JavaScript handles status, reconnect, controls and keeping
playback near the live edge. While playing, a backlog exceeding 1.5 seconds
reopens the feed at a fresh IDR instead of seeking through stale buffered
video. Pausing still holds the picture; resuming returns to live automatically.
Each connection gets five seconds to settle before checking for a backlog.
Each fragment carries a `tfdt` decode timestamp and uses moof-relative
addressing, matching Chromium's fragmented-MP4 requirements. Stream geometry
changes close the private feed so the page reconnects with a new MP4
initialization segment. A viewer waits for an IDR before decoding, so initial
display can take up to the configured one-second GOP.

H.265 uses an `hvc1` sample entry with VPS/SPS/PPS in the initialization
segment. If native playback reports an unsupported format or decoder error, the
page starts a same-origin worker and downloads the HEVC-only FFmpeg WASM build.
The worker reads the selected fMP4 feed at the next keyframe and sends decoded
pictures to the player. Its status includes `HEVC WASM`. This works over plain
HTTP and keeps the camera encoder and concurrent RTSP clients on H.265.
Rebuild the bundled decoder with `sh web/hevc/build.sh`. See the
[MT11 HEVC live test](../sitl/README.md#hevc-live-view) to compare it with
H.264 and open the same HEVC stream over RTSP.

With a 20 Hz terrain SITL stream running, `python3 web/tests/test_live_firefox.py`
checks pause, automatic catch-up and presented frame rate using a temporary
Firefox profile. For the HEVC fallback, start SITL with
`CAMERA_GIMBAL_SITL_FRAME_CLOCK=1` on the same host as Firefox. The renderer
marks live frames with their render time so the test can measure displayed lag. Use `--url http://127.0.0.1:8081/live` for a different server
and `--headful` for an unobscured test window instead of headless playback.

Manual pan/tilt is disabled until explicitly enabled on the page. Each held
direction request uses the selected 5--60 degrees/second command rate (30 by
default) for 180 ms and the HTTP worker then sends three stop packets. This
bounds motion even if the browser disconnects. Centre and 1.0x--10.0x zoom are
one-shot operations. Optical moves may take several seconds; the control API
allows five seconds for their completion and queued lease renewals. Command
rejection is reported without releasing a valid lease; failed renewal still
disables manual control. Rapid zoom requests are coalesced to the newest value.
The live gimbal panel updates roll, pitch and yaw angles
and angular rates at 4 Hz, with yaw positive to the right. Aircraft, MAVLink
and Lua gimbal controllers can
still conflict with manual commands, which is why the page presents an
explicit warning and enable control.

The Status page's **SoC temperature** is the average of the SS928V100's three
on-die sensor channels. The stock kernel has no thermal/hwmon driver, so the
service maps the documented status-register page read-only through `/dev/mem`
and applies the vendor boot SDK conversion. No sensor control registers are
written; failed mappings or implausible raw values display as unavailable.

The Sensors tab sends the read-only SIYI rangefinder (`0x15`) and one-shot
full-frame temperature (`0x14`) queries to the running camera application every
500 ms. The MT11 stops replying to range requests while its laser is disabled,
so the page reports **Disabled** when the thermal query succeeds but no range
reply arrives. The adjacent **Enable/Disable** button sends laser-state command
`0x32` explicitly; enabling it turns on the physical laser. A zero range means
the laser is enabled but there is no valid return. Thermal minimum and maximum
values include their frame coordinates. CPU temperature is the same read-only
three-channel SS928V100 measurement used on Status. **Capture photo** sends
SIYI shutter command `0x0C 00`, waits for explicit `0x0B` success feedback, and
then shows the newest JPEG captures from `/mnt/DCIM/capture`. The ArduPilot
package defaults `capture.photo_scope` to `all`, producing wide, zoom and
thermal-display JPEGs plus raw radiometry.

The Files tab starts at `/mnt`, but can browse and download regular files from
other absolute paths for diagnosis. It serves common image and video types with
their correct MIME types and supports HTTP byte ranges so browser video players
can seek. File transfers run in short-lived worker processes so a large video
download does not block status and control requests. Click a Name, Type, Size,
Modified or Mode column header to sort; click again to reverse direction. Size
and date use their numeric values. Parent navigation and directories stay above
files, and the selected sort order is remembered within the browser tab.

MISB `.ts` recordings also play on the File viewer page in browsers supporting
H.264 Media Source Extensions (including Chrome and Firefox). The bundled,
Apache-2.0-licensed mpegts.js 1.8.0 transmuxes the video in the browser; the camera
only serves the original bytes, without transcoding. Licence texts and component
attributions are bundled in `webroot/mpegts-license.html` and documented in
`THIRD_PARTY.md`. Playback does not require an Internet connection or HTTPS.

The TS player reads small HTTP ranges at the start and end to establish the
timeline, then buffers a short section around playback. Seeking into an unread
part uses bounded timestamp/keyframe probes and restarts at a nearby keyframe;
it does not download or index the whole recording. Each seek has an aggregate
probe budget of at most 64 MiB (less for smaller files; recordings under
8 MiB may be read completely during a difficult seek). Failed probes leave the
previous playback window usable. An undecodable input
also stops fetching after 32 MiB without buffered video progress. Its time display and seek bar
refer to the complete recording, even after a range seek. Pausing stops further
prefetch once the short buffer fills. Opening an active recording uses its length
at that moment; reopen the page to include subsequently recorded frames. MP4
recordings retain the native browser player. Download always retrieves the
original file, including embedded telemetry; the simple Files player displays
video only. Browsers without the required decoder show a download fallback.

The dependency-free `make -C web test` checks TS program parsing, wrapping PTS,
variable-bitrate seeks, HTTP/authentication, and pending-play/error lifecycles.
The player targets the camera muxer's continuous PTS timeline, random access
flags and repeated codec headers at keyframes; arbitrary third-party TS clock
discontinuities are not supported.

The opt-in Firefox regression test exercises decoded playback, bounded network
reads, paused buffering, and unbuffered seeks using a temporary profile. Run it
inside a dedicated Xephyr display against a completed recording of at least
32 MiB and two minutes (use the actual server-side path in SITL):

```sh
DISPLAY=:100 python3 web/tests/test_ts_playback_firefox.py \
  --url http://127.0.0.1:8081 --recording /mnt/DCIM/record/example.ts
```


Deletion has a deliberately narrower boundary than reading: `/mnt` itself and
everything outside it are rejected. The server resolves the target again at
deletion time, does not follow symlinks while recursively walking directories,
and removes an in-tree symlink itself rather than its destination. Deletion is
permanent and has no trash/recovery layer.

Typed saves update only known keys and preserve the rest of the vendor
configuration file, including comments and unknown settings. The raw editor is
provided for vendor-specific values that are outside the public camera-app
configuration API.

Browse to `http://192.168.144.25/`, which opens the login page, and log in as
`admin`. To inspect or change the password, open the **Users** tab. The save is atomic and fsynced;
the new password applies to the next login or Basic request and is preserved by
subsequent custom firmware overlays. The same page lists the current SSH public
keys and uses a file picker to atomically add one or more selected `.pub` files.
The browser reads and combines the files locally before submitting them to the
server-side batch validator. It writes
both persistent `/app/dropbear/authorized_keys` and the live
`/dev/dropbear-auth/authorized_keys` copy atomically with mode 0600. Removal
requires an explicit checkbox, and the server refuses to remove the last usable
key; add and test a replacement first.

The command-line equivalents for password inspection or replacement are:

```sh
ssh MT11 'cat /app/web.pass'
ssh MT11 'printf "%s\n" "new-password" >/app/web.pass && chmod 0600 /app/web.pass'
```

The password change applies to the next login and to the next HTTP Basic
request; browser sessions that are already logged in stay logged in. No
service restart is needed. The length limits (8 to 128) are UTF-8 bytes.

The blue **Upgrade Firmware…** button on the Status page opens a native file
picker for packages named `MT11_FW_*.bin` up to 128 MiB. The authenticated
browser sends the binary body
directly rather than wrapping it in a memory-heavy multipart form. The server
checks its per-process CSRF token before reading the upload, streams bytes to
`/mnt/.apcam-fw-upload.partial`, fsyncs and globally syncs the complete
temporary file, then atomically renames it to `/mnt/NAME.bin`, fsyncs the
directory and syncs again. The vendor updater matches any file starting with
`MT11_FW_`, so the temporary name must not: an upload staged as `NAME.bin.tmp`
was taken mid-upload, and the updater killed the web server and stopped the
upload. Interrupted uploads remove the temporary file, and a staging file left
by a power loss is replaced by the next upload. A lock serializes uploads
and lets you delete the staging file from the Files page only when no upload
is in progress. You can still delete other files during an upload.
Once publication completes, the browser continues the progress display while
polling the camera. A temporary network loss is treated as the expected
reboot, and a new web-server process token confirms that the upgraded camera
has returned. The wait times out after 120 seconds with a power/network
diagnostic rather than claiming success.
The stock updater scans `/mnt` approximately every five seconds. Uploading
firmware can erase the kernel and rootfs, so stable power is mandatory.

On the XFRobot Z1-Mini the same button accepts `Z1Mini_AP_*.gcu` overlays and
the web server installs them itself. The upload is streamed to `/tmp`, the ZIP
listing is checked against the generated package's file allowlist (required
files present, bounded central directory and total extracted size), the archive
is extracted one file at a time with the camera's `unzip` into
`/opt/bin/gcu.new`, `SHA256SUMS` and the manifest target are verified, and the
new tree is atomically exchanged with `/opt/bin/gcu` before the camera reboots.
If the filesystem does not support atomic directory exchange, the upload fails
while preserving the existing installation. Rejected packages leave the
installation untouched.

Custom firmware packages carry `/app/camera.ini.default`, not
`/app/camera.ini`. Early startup copies the default only on a first install or
after deliberate removal of the persistent file, so Parameters-page settings
survive later firmware upgrades.

Camera stdout/stderr is piped through the same binary's
`--capture-app-log` mode. Vendor output is written to
`/run/siyi_camera_app.log`; ArduPilot camera app output is written to
`/run/camera_app.log`. Each log rotates at 512 KiB and retains one previous
segment, so verbose output cannot consume the application flash or grow
without bound. ArduPilot camera app lines without the application's millisecond
timestamp, such as SS928 SDK output, are timestamped by the collector. The web
page displays the newest 256 KiB for the running app.

## Gimbal controller status and settings (A8)

The A8 pages show and set up replacement gimbal MCU firmware. Stock gimbal
firmware does not report these values: the pages then say **Unavailable**, and
video, photo, zoom and manual control work as before. The private link messages
are defined in [`gimbal_mcu_link.h`](../include/apcam/gimbal_mcu_link.h).

- **Status** shows both firmware versions, mode, control owner, measured pose,
  health, faults and the age of the readings. Readings older than one second
  are marked stale.
- **Status** also has *Motors off*. It releases the gimbal motors whoever is in control, including
  the vehicle, and the camera may drop. The page says they are off only once the gimbal has confirmed
  it. They stay off until the power is switched off and on, also after a restart of the gimbal, and
  every request to move is refused. The page then says so in place of the state.
- **Parameters** has *Gimbal controller settings*, with units and limits. A
  saved value is read back from the gimbal before it is shown as saved.
- **Live** shows the control owner. Manual control is refused while another
  controller owns the gimbal, and ends if one takes over. It cannot take the
  gimbal from the vehicle.

Scripts use the same routes as the pages, with HTTP Basic authentication:

| Request | Answer |
| --- | --- |
| `GET /gimbal/status.json` | All status fields, and the `csrf` token which every POST needs |
| `GET /gimbal/parameters.json` | `available`, `error`, `message` (on error) and `parameters` |
| `POST /gimbal/parameters` | Form fields `csrf`, `request`, `name`, `value`. Saves one setting |
| `POST /gimbal/motors-off` | Form field `csrf`. `confirmed` is true once the gimbal says its motors are off. Errors: `unsupported` (gimbal firmware too old), `stale` (link lost), `no_answer`, `busy`, `csrf`, `camera_unavailable` |
| `POST /live/control` | Form fields `csrf`, `action`, `lease`, `seq`, `value`. Send `Accept: application/json` for JSON |

```sh
camera=http://192.168.144.25; login=admin:ardupilot
csrf=$(curl -su $login $camera/gimbal/status.json | jq -r .csrf)
curl -su $login $camera/gimbal/parameters \
  -d csrf=$csrf -d request=1001 -d name=yaw_rate_max -d value=30
```

Status fields:

- `freshness` is `fresh`, `stale` or `unavailable`, for `gimbal_version`, `state`, `mode`,
  `control_owner`, `health`, `faults`, `boot_id` and `uptime_ms`. `age_ms` is the age.
  Stale readings keep their last value. Unavailable readings are `null`. Stock firmware can
  still give a `gimbal_version`.
- `pose` has its own `freshness` and `age_ms`, with `roll_deg`, `pitch_deg` and `yaw_deg`.
- `state`: `boot`, `checks`, `ready`, `active`, `fault`, `update_pending`.
  `mode`: `hold`, `angle`, `rate`, `recenter`. `health`: `unknown`, `ok`, `degraded`, `failed`.
  `refusal` is why a motion command was refused in the last second, such as `no_attitude`,
  `no_heading` or `lease_held`, otherwise `none`. `yielding` is true while an axis gives way to
  an outside force with reduced drive. `stop_reason` is why motion last stopped: `none`, `disarmed`,
  `no_sender`, `fault`, `update`.
- `control_owner` is who the gimbal says is moving it: `none`, `camera`, `vehicle`, `web`,
  `diagnostic`. `camera_control` is who holds control inside the camera: `none`, `web`, `survey`.
- `motors_latched_off`: true after *Motors off*, until the power is switched off and on. `state` can
  still be `ready`. Manual control then answers `motors_latched_off`.
- `motors_off_supported`: whether the gimbal firmware has *Motors off*, `null` while there is no link.
- `camera_running`, `camera_version`, `camera_git_hash`.

Saving a setting:

- `request` is a number from 1 to 4294967295 chosen by the client, different for each change.
  To retry, send the same number and value: a change already stored is not stored again.
- Success is `{"ok":true,"request":…,"changed":…,"parameter":{…}}`. `changed` is false if the value
  was already stored. `parameter` has `name`, `type`, `value`, `default`, `min`, `max`, `unit`
  and `writable`, as read back from the gimbal.
- Failure is `{"ok":false,"error":"…","message":"…"}`. `error` is one of `unavailable`, `stale`,
  `camera_unavailable` (503), `no_answer` (504), `unknown_parameter` (404), `out_of_range`,
  `invalid_value`, `invalid_request` (400), `read_only`, `busy`, `request_reused` (409),
  `not_saved` (500), `csrf` (403). `message` is in the page language. After `no_answer` the change
  may have been stored: retry with the same number, or read the setting. After every other error
  except `camera_unavailable` and `not_saved` the stored value is unchanged.
- Saving never arms or moves the gimbal.

Moving the gimbal:

1. `action=acquire` returns `lease`. Send it with every other action, and `action=renew` at least
   every 5 seconds. Without it, control ends.
2. `left`, `right`, `up`, `down` move for 180 ms at `value` (5 to 60) degrees per second. Repeat to
   continue. `center` and `stop` need no value.
3. Give each movement a higher `seq`, starting at 1 after `acquire`. Repeating a `seq` repeats the
   answer, not the movement. A movement without `seq` has no such protection. A `stop` without
   `seq` always stops.
4. `action=release` stops and gives control back.

JSON errors are `in_use`, `lease_lost`, `owned_elsewhere`, `not_active` (409), `stale`,
`camera_unavailable` (503), `invalid_request`, `invalid_value` (400) and `camera_error` (500).

`make -f tools/dev.mk gimbal-mcu-web-test` runs the same checks from a script and in a browser
against the A8 SITL. It needs the Python `playwright` package and Chrome.

## SIYI A8 mini build

The same source builds `a8-web` for the SIYI A8 mini with `make -C web
a8-web` (`-DAPCAM_TARGET=APCAM_TARGET_A8`, ARMv7 hard-float, dynamically linked against
the camera's glibc 2.30). That variant serves the Status, Parameters, Raw
config, Users, Files, Live, Photos and Debug pages against the A8 layout:
`camera-app` and this server under `/customer/camera-app`, the live
`camera.ini` and `web.pass` under `/config/camera-app`, login sessions in
`/tmp/a8-web-sessions`, media on `/mnt/mmc` and logs in `/tmp`. The MT11-only features are compiled out: LiDAR and
thermal readouts, SSH key management and the SoC temperature. Camera restarts use the A8 package supervisor's request counter. A failed camera
leaves the web service available for diagnosis and restart. Vendor switching
and automatic fallback are no longer supported.
Firmware upload accepts `A8_FW_*.bin` and writes it to the card as
`SIYI_4K_MINI_UpgradeSD.bin`, which U-Boot installs on the next reboot.
`make -C web test` also compiles the A8 variant on the host.

## Build

```sh
make -C web
make -C web test
```

The repository-level `make sitl` also builds a host web binary whose writable
paths are confined to `build/sitl/runtime`. It runs against the real host
`camera-app`, synthetic native video and the separate UDP gimbal simulator;
see [`../sitl/README.md`](../sitl/README.md).

The normal build is statically linked for AArch64. The host integration test
covers the login form, session cookies and logout, language selection and
rendering in all three languages, HTTP Basic authentication and its password
rollover, CSRF rejection, multi-key atomic add,
duplicate rejection, last-key removal protection, mocked SIYI LiDAR/thermal
decoding, native video relay, bounded variable-rate PTZ packets, attitude and
angular-rate rendering, JavaScript syntax, shutter feedback, photo-gallery
serving, firmware-name checks,
atomic publication, collision handling and interrupted upload cleanup.

## Deploy an update

```sh
rsync -av web/mt11-web MT11:/app/bin/mt11-web.new
ssh MT11 \
    'chmod 0755 /app/bin/mt11-web.new && mv /app/bin/mt11-web.new /app/bin/mt11-web'
```

Restart only the web service after replacing the executable. The persistent
`/app/app_init.sh` starts the selected camera through the matching log capture
mode, then starts the control server with:

```sh
/app/bin/mt11-web -p 80 >/run/mt11-web.log 2>&1 &
```

Runtime output goes to `/run/mt11-web.log` to avoid writing routine logs to
flash.

AP CameraGimbal is the only selectable application. Legacy application-selection
files are ignored. Runtime restarts preserve the web service and settings;
failures never start the vendor camera application. The AP app serves raw thermal
frames on TCP 7345 on targets with that capability.

Target properties and platform paths come from [the target headers](../include/apcam/README.md).

## C++ server and installed webroot

`APC_HTTPRequest` owns each request buffer and parsing limits;
`APC_HTTPResponse` owns response framing and the browser security policy.
Authentication, language selection and firmware transactions retain their
existing routes. Page-specific data and escaped values are passed to HTML
fragments in `webroot/`; small conditional rows stay with their C++ renderer.
All substantial JavaScript and CSS are ordinary files there. Translated scripts
still receive a per-request `L` object before their JavaScript body.

`APC_WebRoot` permits only names in the build-generated asset manifest. It
opens flat regular files relative to a directory descriptor, refuses symlinks
and special files, and limits each asset to 256 KiB. HTML fragments are private:
only explicit script/style routes are served. Their `{{0}}` substitutions are
values already escaped by the page for the destination context; templates are
never used as printf format strings. Missing or invalid templates fail the
whole page rather than publishing truncated forms. Missing or unavailable
assets return HTTP 503 with a reinstall message on cameras without the recovery
UI described below.

Every firmware package installs `webroot` alongside the application data
(`APP_DIR/webroot`); updating an executable alone is no longer a complete web
installation. `make -C camera_app install-web` transfers the complete webroot
before replacing and restarting the web binary. Its destination defaults to
`/app/webroot` and can be changed with `REMOTE_WEBROOT`; a failed transfer
stops the installation before restart. ZR10 and Z1-Mini packages include assets
in their checksums. Native
SITL uses the source webroot, and the standalone Windows payload includes its
own copy selected with `CAMERA_GIMBAL_SITL_WEBROOT`. There is no dependency on a
system web server, JavaScript package manager or an internet-hosted UI bundle.

Z1-Mini has an asset-independent recovery page when any webroot file is missing
or unavailable. Open the camera's main URL, log in with the existing credentials
and upload a complete `Z1Mini_AP_*.gcu` package. Its small built-in login/upload
page uses the usual authentication, CSRF checks and atomic firmware installer.
Only the upload JavaScript is also compiled into the Z1 server, generated from
the normal source; no CSS, templates or external JavaScript files are needed.
The normal UI returns automatically when all assets are installed.

VPN on ZT30 and MT11 is configured under Parameters → Network and defaults off.
See [VPN setup and build notes](../packaging/vpn/README.md).
