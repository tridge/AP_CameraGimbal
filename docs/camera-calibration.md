# Camera calibration, gimbal mounting and field of view

The pose a camera attaches to its images comes from the gimbal's own angle feedback and the
nominal field of view of the lens. On the MT11, first account for the angle between the
aircraft and the fixed gimbal base. A pitch error here can appear as opposite roll errors
when looking left and right. A single lens trim cannot cancel both.

Each lens also has two independent corrections.

- a **trim**: a constant rotation between where the camera reports it is looking and where it
  really looks;
- a **focal scale**: a correction to the lens's field of view.

The values are measured from a flight by structure from motion, written to a JSON file, loaded
on the camera's web page and stored on the camera. The default is no correction.

## Gimbal gyro calibration

On SIYI MT11, A8, ZR10 and ZT30, **Status → Gyro temperature** reads the
gimbal IMU in °C, including when BIN logging is off. A missing or stale reply
shows as unavailable. The command sequence comes from the MT11 firmware.
Support on the other SIYI models is assumed.

1. Disarm, stop other gimbal controllers and let the temperature stabilize.
   Support the camera on a stationary surface. Allow the gimbal to go limp
   and leave room for it to move again when the motors restart.
2. Choose **Parameters → Calibration → Calibrate Gyro** and confirm. This
   action is independent of lens and mount settings. It can replace gyro
   offsets stored in the gimbal MCU. Keep the camera completely still.
3. Wait for **Gyro calibration saved** and check that stabilization has
   resumed. A timeout leaves the result unknown. The motor enable command
   has no acknowledgement, so check motor operation even after success.

The camera app first checks for motion with private `11/78` action 2. It
polls action 0 to discard any earlier result. If the MCU does not reply
within 1.5 seconds, calibration stops with the motors still enabled.
Otherwise the app requests motor release with `11/7A` and waits 1.5 seconds
for the gimbal to settle. It starts calibration once with `11/78` action 1
and polls action 0. After release, the app requests motor enable three times
on completion, failure or timeout even if the browser closes.
If writes keep failing for two seconds it reports a fault and continues trying
once per second. A camera app restarted with the motors released enables them.
The page checks the run ID before showing a result.
It rejects a start when the last known vehicle state is armed or manual
control or a survey has the gimbal. A standalone bench setup can calibrate
without a flight controller.

## Angle units

Enter mount and lens angles in **degrees** on the web page, in the INI file and over
MAVLink (`REAL32`). Each angle must be between −30° and +30° inclusive. The camera checks
the range before rounding to 0.01°. Focal scale and calibration IDs keep their existing units.

If you used an earlier build, divide any centidegree angles in INI or MAVLink parameter
files by 100 **before starting the new camera app**. For example, change
`wide_roll = -105` to `wide_roll = -1.05`. An INI angle outside ±30° prevents
camera-app from starting. An old value such as `wide_roll = 20` still loads
but means 20° until you change it to 0.20°. Calibration JSON files already use degrees and need no conversion.
Recordings still use integer centidegrees in `optics.trim_cd` so lens checksums and
tools that read existing flights remain compatible.

## MT11 gimbal mount

Measure the fixed base relative to the frame in which ArduPilot reports attitude, including
any AHRS alignment. Use forward, right, down axes. Positive roll means right side down,
positive pitch means nose up and positive yaw means nose right. Leave `MOUNT_ORIENT`
at the setting appropriate to the installation.

| MAVLink parameter | Key in `[calibration]` | Units and range |
| --- | --- | --- |
| `CAL_G_ROLL` | `mount_roll` | degrees, −30 to +30 |
| `CAL_G_PITCH` | `mount_pitch` | degrees, −30 to +30 |
| `CAL_G_YAW` | `mount_yaw` | degrees, −30 to +30 |

All three default to zero and apply to the whole gimbal. With `MAV_GMB_STATE=1`, the camera
sends the fixed base attitude to the controller in SIYI `0x22`. For mount angles in radians,
`B = Rz(yaw) Ry(pitch) Rx(roll)` maps base axes to aircraft axes. The outgoing attitude is
`R_NED_from_aircraft B` and the body rates are `Bᵀ ω_aircraft`. The camera leaves ArduPilot
telemetry, position, NED velocity and packets from external SIYI clients unchanged.
The effect on images comes through the controller's estimate. Never apply the same
correction again to its output or as a lens trim. The frame's `optics` field describes
lens corrections only.

`CAL_G_YAW` corrects only the attitude sent to the controller. The camera still treats
the gimbal's reported yaw as relative to the aircraft's nose, so ROI pointing and the yaw
attached to images do not include it. With a large base yaw, expect both to be off by about
that angle.

In **Parameters → Calibration**, load [the −5° pitch example](mt11-mount-minus5.json)
and press **Save** to try a base pitched five degrees nose down. This sets roll and yaw
to zero and pitch to −5°, leaving every lens untouched. Confirm the angle on the airframe
and check the horizon looking both left and right before flight. **Clear Gimbal mount**
followed by **Save** restores the zero defaults.

## Lens trim and focal scale

Trim is three angles, roll, tilt and pan, in the camera's own axes: forward along the view
axis, right in the image, down in the image. They form a rotation vector applied on the right
of the reported camera rotation: `R_true = R_reported * exp([roll, tilt, pan])`. Positive tilt
means the camera really looks higher than reported, positive pan further right, and positive
roll turns the image's right-hand side downward.

Focal scale is true focal length divided by nominal. The corrected field of view is
`2 atan(tan(hfov / 2) / focal_scale)`, where field of view means the angle across the full
width of the image. The scale is chosen so the image's left and right edges are in the right
place; a lens with strong distortion is then slightly wrong in between.

A fit is made at one zoom. The trim is used at every zoom. The focal scale is also used at
every zoom of that lens, which is an assumption.

## Measuring one

`tools/GaussianSplat/telemetry_trim.py` compares the telemetry pose of each frame with the pose
structure from motion recovered for it (an `sfm.py` work directory):

    telemetry_trim.py --fit SITE_A --test SITE_B --lens zoom --camera-model ZT30 --out cal.json
    telemetry_trim.py --report SITE_A        # diagnostics only

The trim is a robust mean of the per-frame rotation differences, with each lap or time segment
counted equally. With `--test` the fitted values are frozen and scored on other frames: rotation
error, and ground and pixel error at the image centre, edges and corners, by lap.

The file always holds the total calibration, to load in place of the camera's current one. A
recording made with a calibration already loaded says in each frame what was applied; the fit
takes that trim off the frame's pose before comparing, so the result is the earlier trim and the
remaining error together, not the remainder to add. The focal scale is always against the
nominal field of view. `evidence.includes_applied` lists the calibrations the frames carried.

Each lens in the file is marked `ok` or `caution` with reasons. Typical reasons: one flight,
one turn direction, no held-out data, a trim component whose confidence interval is wide, a
zoom lens fitted at one zoom, or a held-out error that did not improve much. `--strict`
refuses to write a `caution` lens.

What to fly: a calibration from orbits in one direction cannot tell a mounting offset from an
error that the turn itself causes. Orbits in both directions, straight passes in opposite
directions and a hover, over textured ground with the camera about 45 degrees down, separate
them.

## The file

`apcg.calibration.v1`. The parts the camera uses:

    {
      "schema": "apcg.calibration.v1",
      "camera_model": "ZT30",
      "lenses": {
        "zoom":    {"id": 953871574, "status": "caution", "reasons": ["single flight"],
                    "trim_deg": {"roll": 1.13, "tilt": -1.56, "pan": -0.21},
                    "focal_scale": 1.0021, "nominal_hfov_deg": 58.1},
        "thermal": { ... }
      }
    }

MT11 files may include a top-level `"mount_deg": {"roll": 0, "pitch": -5, "yaw": 0}`.
Supply all three angles in degrees within ±30°. The browser rounds to 0.01°.
Use an empty `"lenses": {}` for a mount-only file. Omitting `mount_deg` preserves the current
mount, so existing lens fits can be loaded independently. MT11 downloads include both
the mount and the lenses. The file's `axes` string describes lens trim only.
`telemetry_trim.py` estimates lens corrections and does not fit the base angles.

Lenses are `wide`, `zoom` and `thermal`. A camera with one fixed RGB lens uses `wide`; the
ZR10, whose one lens zooms, uses `zoom`. Each lens `id` is a checksum of the values the camera
stores for that lens, so a lens whose numbers were edited by hand is refused. The file also
holds the evidence: frames used, confidence intervals, per-segment values and the held-out
scores.

## Loading it on the camera

On the web page, Parameters, Calibration tab:

- **Load calibration file** reads the file in the browser, checks it against this camera
  (model, lenses, ranges, checksums), fills the fields for the lenses the file and the camera
  share, and shows each lens's status and reasons. Nothing changes on the camera until you
  press Save. It takes effect at once, without a restart.
- **Clear** sets a lens back to no correction.
- **Download** saves the camera's current values as a file, for another camera or for the
  record. It holds the values only, not the evidence.

The values are ordinary parameters, one set per lens (`W` wide, `Z` zoom, `T` thermal):

| Parameter | Meaning |
| --- | --- |
| `CAL_x_ROLL`, `CAL_x_TILT`, `CAL_x_PAN` | trim in degrees, −30 to +30 |
| `CAL_x_FOCAL` | focal scale × 10000, 9000 to 11000; 10000 is no change |
| `CAL_x_ID` | checksum of the calibration the values came from; 0 if none or edited by hand |

Changing a lens's trim or focal value over MAVLink or in the web page's Calibration tab clears
its `CAL_x_ID`, so the ID only names values that came unchanged from a calibration. A hand-edited
INI, or the form saved without JavaScript, keeps the ID. Classic MAVLink parameter reads can
round IDs above 2²⁴, and the camera rejects classic ID writes of 2²⁴ or greater. A parameter-file
restore sets the ID before the trims and so ends with an ID of 0. Import the calibration file
again to restore the exact ID.

A calibration belongs to one camera on one airframe. Remounting the camera, or changing the
gimbal, calls for a new one.

## Where the camera applies lens corrections

With a calibration stored, the pose and field of view the camera attaches to imagery are
corrected for the lens that took the image:

- video telemetry, live and recorded: the APCG JSON and the MISB KLV;
- raw thermal frame metadata;
- photo EXIF and XMP;
- survey spacing, footprints, sidecar files and capture notices;
- `CAMERA_FOV_STATUS`, `CAMERA_IMAGE_CAPTURED` and the field of view in the video stream
  messages.

Every copy of one image carries the same pose. Telemetry says what was done: each frame's
`optics` object names the lens and has `state` `applied`, with the values, or `raw`. A tool that
reads a recording must not apply a calibration to a frame marked `applied`. MISB, photo EXIF/XMP
and survey sidecars have no such field; their values are corrected whenever the camera has a
calibration, so keep a record of when one was loaded.

Not corrected, and still in the gimbal's own frame:

- `GIMBAL_DEVICE_ATTITUDE_STATUS`, which the autopilot uses as the mount attitude, and the
  `GIMB` log record;
- pointing: a region of interest or "point here" command centres the uncorrected view axis,
  so the target sits off-centre by the trim;
- image tracking.

So a ground station that projects video from the gimbal device attitude, as MAVProxy's map
projection and video clicks do, is not improved by a calibration; one that uses the telemetry
in the video, or `CAMERA_FOV_STATUS`, is.

On a camera whose gimbal reports its commanded angle rather than a measured one (the
Raspberry Pi and CADDX build), a trim can only correct mounting.

## Known limits

- A side-by-side frame shows two lenses, so its telemetry has lens `none`, no gimbal attitude
  and no field of view. For this composite view, `CAMERA_FOV_STATUS` reports NaN for all
  quaternion components and both field-of-view angles.
- While the lens or the main and sub streams are being switched, a frame already in the
  encoder can be labelled with the new lens for a moment.
- A photo request is recorded three times, each at its own instant: the log record before the
  capture, the image's EXIF when it is written, and the capture notice afterwards. Each uses
  the calibration, but they are not one pose. The notice and the log record use the thermal
  lens for thermal-only captures and the selected lens for all-lens captures.
- The vertical field of view in MISB (tag 17) is derived from the encoded picture shape, as
  before, which is not the sensor's shape for a stretched thermal stream.
- A file converted by a tool that replaces the pose from another source can keep an `applied`
  mark that no longer describes its pose.

## Trying a lens calibration on an old recording

The viewer applies only lens corrections. It cannot rerun the controller's estimator with
different mount angles on a recording.

The video viewer (`tools/viewer`) loads a calibration file in Settings and applies it to its
projections of a recording, so a calibration can be checked against the map before it goes on
a camera.

## Simulation

The SITL renderer can draw a synthetic scene of ground landmarks as a camera with a known
optical error would see them:

    CAMERA_GIMBAL_SITL_SCENE=landmarks
    CAMERA_GIMBAL_SITL_OPTICAL_ERROR="rgb:1.2,-1.7,0.4,1.012;thermal:-0.8,1.3,-0.6,0.991"

with `CAMERA_APP_SITL_TERRAIN` pointing at `sitl/terrain_video.py`. The four numbers are roll,
tilt and pan in degrees and the focal scale. Reported telemetry stays nominal.
`sitl/test_calibration.py` finds the landmarks in the decoded video, projects them with the
frame's own metadata and checks that the ground error equals the injected one without a
calibration and disappears with it.

## Results on the 2026-11-26 flight

One flight of a ZT30 on a multirotor, clockwise orbits of two sites about 100 m in radius, at
1x zoom. Each calibration was fitted at one site and scored, unchanged, at the other. Errors
are ground distances against the structure-from-motion camera, median / 90th percentile.

| Fit → test | Frames | Rotation error (rms) | Image centre | Image corners |
| --- | --- | --- | --- | --- |
| RGB, A → B | 1,197 | 2.62° → 1.36° | 6.96 / 8.00 m → 2.03 / 3.81 m | 7.83 / 19.32 m → 2.97 / 6.53 m |
| RGB, B → A | 1,170 | 2.90° → 2.37° | 7.54 / 12.44 m → 3.31 / 10.45 m | 8.53 / 21.32 m → 4.90 / 15.47 m |
| Thermal, A → B | 1,961 | 2.11° → 1.31° | 5.64 / 6.91 m → 1.48 / 3.59 m | 5.71 / 8.88 m → 1.74 / 4.47 m |
| Thermal, B → A | 1,347 | 2.40° → 2.03° | 5.86 / 10.01 m → 2.50 / 7.83 m | 5.76 / 10.18 m → 2.66 / 8.22 m |

The fitted trims were about +1.1° to +1.5° roll and −1.6° tilt for RGB and +0.7° to +1.0° roll
and −1.1° to −1.4° tilt for thermal. The focal scales were within 0.4% of 1; nearly all of the
improvement is from the trim.

The trim did not transfer well to frames outside the steady orbits: on entry to the site B
orbit the corrected error was still about 10 m, and on the straight legs between orbits the
RGB median only fell from 8.9 m to 7.6 m. Part of the offset therefore depends on the
manoeuvre and is not a fixed mounting error. All four calibrations are marked `caution`: one
flight, one turn direction, wide confidence intervals. There was no surveyed ground truth; the
reference shares the aircraft's GPS.
