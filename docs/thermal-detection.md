# Thermal hotspot detection

Cameras with a raw thermal sensor (MT11, ZT30) can scan the 16 bit thermal frames for a compact
heat source, work out where it is on the ground and report it over MAVLink. It is off by default.

## Method

Each scanned frame is reduced to a histogram of 0.25 °C bins. Walking down from the hottest bin,
the detector looks for the widest run of empty or nearly empty bins that has between 3 and 16,384
hotter pixels above it. "Nearly empty" is the stray pixel allowance (`DET_ALLOW`): by default up
to as many stray pixels as there are hot pixels, capped at 64.

A frame is a detection when that gap is at least `DET_GAP` wide (default 8 °C) and at least three
of the pixels above the middle of the gap fall inside one 33×33 pixel window. The reported image
position is the centroid of those pixels in the best window, and the peak is the hottest of them.

Frames are skipped when the sensor output is unusable: all zero, a median below −29 °C (taken as
the lower edge of the 0.25 °C bin holding the middle pixel), or a raw range under 1 °C.

Limits:

- One detection per frame. A second source in the same frame is not found, and a strong source
  can hide a weaker one for as long as both are in view.
- The method was tuned on small hot sources. Its behaviour on a large fire has only been tested
  on synthetic images.

## Position

The pixel is projected to the ground from the vehicle position and gimbal attitude at the time
the frame arrived, using the thermal field of view. The ground height comes from the camera's
terrain data at the point the ray lands, or from the autopilot's `TERRAIN_REPORT` when the camera
has no terrain data there. The autopilot's height is accepted under the survey terrain settings
(`SURV_TERR_MS`, `SURV_TERR_M`, `SURV_TERR_TOL`). The ray is followed out from
the camera to the first ground it meets, in steps of 10 m (25 m beyond 500 m), so a ridge in the
way is where it stops; a feature narrower than a step can be missed.

A detection gets no position, and is not reported, when:

- the camera has no fresh vehicle position, vehicle attitude or gimbal attitude for the frame;
- the thermal field of view is not set (`THERMAL_HFOV_CD` of 0 on the ZT30);
- there is no ground height, or terrain data for the area is still loading;
- the ray is less than 5° below the horizon or the target is more than 5 km away.

## Objects and reports

Detections within `DET_RADIUS_M` metres of each other are one object. Each object gets an ID,
counting from 1 since the camera started. Its reported position is the mean of its detections,
weighted towards the latest fifty.

- The first report of an object is sent as soon as it is detected, or after a second detection
  within `DET_CONFIRM_MS` when that is set.
- After that an object is reported at most once a second, and only when it has been detected
  again since its last report.
- An object that has been reported and is then not detected for `DET_LOST_MS` gets one final
  report marked lost. So does every reported object when detection is turned off. An object
  that was never reported is dropped without a report.
- A lost object is remembered. When something is detected within `DET_RADIUS_M` of it again,
  minutes or hours later, it is the same object: it is reported under the ID it had, as an
  update without the first-report flag. With `DET_CONFIRM_MS` set it must be confirmed again
  first, by two detections after it was lost.
- On the MT11 a frame handed over 500 ms or more after it was captured is not scanned.
- Up to 8192 objects are remembered until the camera restarts, which takes about 1 MiB when
  full. Beyond that a new object takes the place of the lost object unseen longest, whose ID
  is then not used again.
- Scan results more than 2 s old, for example after the video pipeline is restarted, are
  discarded.

Position noise larger than `DET_RADIUS_M` splits one source into several objects, and sources
closer together than that merge.

## MAVLink message

Reports are sent as `DATA96` from the camera component, with `type` 68 and `len` 80. The data
is little endian and holds the fields of the `CAMERA_DETECTION` message except `text`: its four
small fields are in the first 8 bytes with a version, and the rest follow from offset 8 in the
message's own order.

| Offset | Type | Field |
| --- | --- | --- |
| 0 | uint8 | version, 1 |
| 1 | uint8 | camera_device_id, 0 |
| 2 | uint16 | type: 1 heat source |
| 4 | uint16 | flags: 1 first report, 2 lost |
| 6 | uint8 | level, 255 (unknown) |
| 7 | uint8 | reserved, 0 |
| 8 | uint64 | time_utc of the image, µs; 0 unknown |
| 16 | uint32 | time_boot_ms of the image, on the camera's clock |
| 20 | uint32 | object_id |
| 24 | int32 | lat, degE7 |
| 28 | int32 | lon, degE7 |
| 32 | float | alt, m AMSL (the ground height used) |
| 36 | float | h_acc, NaN |
| 40 | float | radius, NaN |
| 44 | float | vel_n, NaN |
| 48 | float | vel_e, NaN |
| 52 | float | heading, NaN |
| 56 | float[6] | data: [0] peak temperature °C, [1] gap °C, others NaN |

A lost report repeats the values and image time of the object's last detection. The gap is the
detector's score; because of the stray pixel allowance it can be slightly wider than the
difference between the coolest source pixel and the warmest background pixel.

## In the raw thermal stream

The same reports are written into the raw thermal stream and recording. Each frame's
`apcg.thermal.v1` metadata has a `detections` list holding the reports of the last two seconds,
16 at most, so a report is repeated over several frames and a reader that misses frames still
gets it. The list is left out when it would be empty.

| Field | Meaning |
| --- | --- |
| `seq` | Counts reports since the camera started; a reader uses it to take each report once |
| `id` | object_id |
| `flags` | 1 first report, 2 lost |
| `lat`, `lon` | Degrees |
| `alt_m` | m AMSL (the ground height used) |
| `utc_us` | time_utc of the image, µs; 0 unknown |
| `image_ms` | Time of the image in ms, on the clock of the frames' `capture_monotonic_us`. The two stamps are taken at different points, and a stream at a reduced rate may not carry the image at all, so the frame nearest in time is only close to it |
| `peak_c`, `gap_c` | Peak temperature and gap, °C |
| `x`, `y` | Raw frame pixel of the object's last detection |

A report is in the frames published after it was sent, which as a rule do not include the
frame it was found in.
When more than 16 reports are sent between two frames the oldest are not written; the gap in
`seq` shows it.

## Parameters

On the Detection tab of the web parameters page, and as MAVLink parameters. All take effect when
saved, without a restart.

| Parameter | Default | Meaning |
| --- | --- | --- |
| `DET_ENABLE` | 0 | Run the detector |
| `DET_GAP` | 32 | Gap threshold in steps of 0.25 °C (32 is 8 °C) |
| `DET_ALLOW` | 1 | Stray pixel allowance for a source of n hot pixels: 0 fixed 6; 1 capped, max(6, min(n, 64)); 2 square root, max(6, √(64n)); 3 fixed 6 up to 128 pixels then √(64n); 4 proportional, max(6, n) |
| `DET_RATE_HZ` | 5 | Frames scanned per second, on average; a frame up to a quarter of the interval early is taken. The ZT30 sensor delivers 15, the MT11 25 |
| `DET_CONFIRM_MS` | 0 | Second detection required within this time before the first report; 0 off. A value under one and a half scan intervals is treated as that; it must also be longer than the gap between frames the sensor actually delivers |
| `DET_LOST_MS` | 3000 | Time without detection before an object is lost; at least two scan intervals |
| `DET_RADIUS_M` | 20 | Detections closer than this are one object |
| `DET_LOG` | 0 | Log the score of every scanned frame to the BIN log |

## Logging

With BIN logging active the camera writes `TDOB` for every report it queues for sending
(whether or not a ground station is connected), `TDCF` when the settings change and `TDST`
counters once a second. `DET_LOG` adds `TDET` for every scan result the main loop receives,
including frames below the threshold, and `TDOT` for each usable frame with the score of an
Otsu threshold on the hottest 3,277 pixels for comparison. Scans dropped because the result
queue was full or the result was stale are counted in `TDST` and not logged individually.
See [BIN logging](bin-logging.md).

## Testing with a recording

`sitl/replay_thermal_detect.py` plays a raw thermal recording through the SITL camera as its
thermal sensor, using the pose, field of view and rotation stored with each frame, and prints
the reports:

    sitl/replay_thermal_detect.py flight_thermal.raw.mkv --backend zt30 --mavlink-port 5770

Replaying a recording needs PyAV 18.1 or later, for the per-frame metadata. A ground station can
connect to that port while it runs. Frames are played in order at their recorded spacing, each
with the pose recorded with it, which the live camera would instead take from its telemetry
history at the frame's time. A pose source recorded as more than 250 ms old is left out, as the
camera would leave it out, so those frames get no position. The ground height is the camera's
terrain data where it has any and otherwise the take-off height; `--ground` sets a height to use
instead.

To see a flight in a ground station as it was flown, add the flight's telemetry log and visible
video:

    sitl/replay_thermal_detect.py flight_thermal.raw.mkv --tlog flight.tlog --rgb flight_rgb.ts \
        --gcs 127.0.0.1:14550 --hold
    mavproxy.py --master udp:127.0.0.1:14550 --map --console

`--gcs` sends the camera's MAVLink to that UDP address. `--tlog` adds the autopilot's messages
from the log, timed by matching the positions in the log to those stored with the frames. The
camera's field of view status and the gimbal's attitude also come from the log, in place of the
simulated ones. If several cameras report pose, use `--camera-component-id` to identify the
camera that made the recording. `--rgb` shows the visible video on the visible stream, placed in
time by its MISB KLV timestamps, and the thermal stream shows the replayed frames. `--hold` waits
for Enter, giving time to set up the ground station.

`camera_app/build/thermal_detect_replay` runs the detector alone on raw frames from standard
input, and `tools/check_thermal_detect.py` compares it frame by frame with saved reference
results.
