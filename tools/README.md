# Tools

- `build_camera_definitions.py` exports each target's built-in camera definition
  XML using the host compiler. `make -f tools/dev.mk camera-definitions` writes these to
  `build/camera-definitions/`; the firmware serves the same XML over MAVFTP.
  `build/camera-definitions/sitl/` holds what each simulator serves.

- `install_build_environment.py` installs x86_64 Debian/Ubuntu hardware-build
  prerequisites and fetches pinned A8/ZR10/Z1-Mini compilers and SDKs. It creates
  an isolated Python environment and `build/environment.mk` for top-level Make.
  Use `--skip-system` to leave system packages alone, or `--targets` to select
  cameras. It never downloads camera firmware bundles.
- `bootstrap_dependencies.sh` downloads and verifies the pinned public SS928
  MPP sample tree and minimp4 header used by target and SITL builds.
- `prepare_xop.py` applies `xop_warnings.patch` to a private RTSP source copy,
  fixing buffer ownership, TCP_NODELAY and compiler warnings. Its default mode
  also prepares Cygwin/macOS sockets; `--native` retains Linux epoll. Unchanged
  files retain their timestamps. Compiler warning checks remain enabled.
- `prebuilt_mt11_tools.py` verifies and unpacks the stripped, compressed MT11
  support tools from `packaging/mt11/tools/`. Normal release builds use these
  binaries without downloading or compiling their sources.
- `build_mt11_tools.sh` is the maintainer rebuild recipe: it downloads, verifies
  and cross-compiles static AArch64
  `rsync`, `strace`, `ltrace`, `tcpdump`, Dropbear and `dropbearkey` binaries for
  `/app/bin` in MT11 packages. See [refresh instructions](../packaging/mt11/tools/README.md).
- `build_mt11_package.sh` creates an MT11 application update from the supported
  in-repository kernel, rootfs and update descriptor. It is normally invoked
  through `make mt11`; web and root passwords default to `ardupilot`
  and can be overridden.
- `repack-root-password.sh` rebuilds the MT11 root filesystem with a supplied
  SHA-512 crypt verifier, `MT11_ROOT_PASSWORD`, or an interactively entered
  password. The package builder invokes it with the configured project value.
  Byte-identical vendor files are stored once, as hard links, which leaves the
  image room to spare in its fixed-size volume.
- `build_a8_package.sh` creates the SIYI A8 mini SD update (`make a8`);
  its first argument is the checked-in platform directory. See `packaging/a8/README.md`.
- `build_zr10_firmware.sh` combines the checked-in ZR10 platform directory with
  the AP application archive, UUID helper and startup scripts to make an SD image.
- `video_telemetry.py INPUT --output telemetry.jsonl` extracts per-frame
  position/attitude SEI metadata from H.264/H.265 files, MP4 recordings or RTSP
  streams. Container/RTSP inputs require FFmpeg; see the
  [schema and timing notes](../camera_app/README.md#video-telemetry-metadata).
- `temp_to_png.py` converts an MT11 640x512 little-endian radiometric `_I.bin`
  capture to a viewable PNG.

These scripts do not download a vendor firmware bundle. Reviewed immutable
MT11 platform images used by the package builder are under
`packaging/mt11/base`.

Native GDB is intentionally not part of the MT11 overlay. A stripped static
GDB 17.2 build occupied 10.2 MiB (4.1 MiB compressed), which is too costly on
the camera's 140 MiB `/app` volume.

- `build_thermal_codecs.sh host|aarch64` builds pinned minimal FFmpeg libraries
  for the MT11 FFV1 stream and the codec benchmark. Invoked by the camera Makefile.
- `replay_raw_thermal.py FILE http://HOST:PORT/vN.mkv [--pw PASSWORD] [--loop]` publishes
  a recorded raw thermal MKV to a SupportProxy video port as a camera does, paced by its
  timestamps, for testing live viewers. Python standard library only.
- `raw_thermal_probe.py URI --mavproxy PATH --output DIRECTORY` captures native
  16-bit FFV1 frames and paired JSON metadata from MT11 or SITL. See the
  [raw thermal testing guide](../camera_app/RAW_THERMAL.md).

## Legacy thermal directories to lossless video

`thermal_to_video.py` converts a flat directory of 640x512 uint16 `.bin` frames
(little-endian by default; `--byte-order big` for ZT30 SD card and MAVProxy
captures, which are stored as gray16le values and restored byte-exact on extraction) to the same FFV1 level-3 Matroska profile used by the MT11 raw
stream. It uses range coding, slice CRCs and independent frames; every sensor
bit is preserved. Install `numpy` and `av>=18.1` in the Python environment.

```sh
python3 tools/thermal_to_video.py /path/to/capture /path/to/capture.mkv
python3 tools/thermal_to_video.py --extract /path/to/capture.mkv /path/to/extracted
```

Both commands print counts and encoding reports the complete container size and
compression ratio. Extraction restores original filenames and file modification
times and verifies each decoded frame against its stored SHA-256. Output files
and directories must not already exist. Results are published only after success;
invalid input, checksum errors and incomplete archives are rejected.

By default, playback timing comes from the camera filenames
`YYYY-MM-DD_HH-MM-SS_MILLISECONDS_I.bin`, sorted by parsed time (so `_13` is
13 milliseconds, before `_100`). Names with an additional host reception timestamp,
such as `2026-08-28_03-08-46_548_I_2026_08_28_13_08_46_880.bin`, also use the
first (camera UTC) timestamp. If any filename lacks that format, file
modification times are used for ordering and timing instead. MAVProxy
`raw_thermal.py` names such as `IMG_0009_2025_12_18_22_15_09_329.bin` hold the
camera time rendered in the GCS's local zone, so they require
`--filename-timezone Australia/Sydney` (or the GCS's IANA zone). `--fps 5` overrides
playback timing with a fixed 5 Hz cadence while retaining original names and
modification times. This does not resample or discard any frames. Gaps in the
original capture are otherwise retained.

The per-frame `apcg.thermal.v1` metadata includes temperature range, original
filename, file modification time in nanoseconds, source SHA-256 and archive frame
count. `capture_monotonic_us` is reconstructed elapsed time plus one microsecond,
marked `capture_clock=reconstructed_relative` and `timestamp_source=legacy_*`;
it is not a recovered hardware clock. Camera filenames are treated as UTC. Old raw
files have no vehicle/gimbal pose, so `telemetry` is null unless `--bin` or `--tlog`
is supplied. Display rotation is 180 degrees by default (upright MT11);
`--rotation 0` changes this metadata only.

`--bin FLIGHT.bin` reconstructs each frame's `apcg.telemetry.v1` snapshot from an
ArduPilot dataflash log. GPS week/ms give the log absolute UTC, so every record
maps to the frames' absolute filename (or modification) time. TimeUS is mapped to
UTC with a least-squares fit, not a single offset: flight controller clocks can
run thousands of ppm off GPS time, and the drift and fit residual are printed. Position (`POS`),
NED velocity (`XKF1` lane 0), vehicle attitude and yaw rate (`ATT`, `RATE`) and
gimbal attitude (`MNT`) are linearly interpolated between the bracketing samples,
with yaw and heading following the shortest arc; each field's `age_ms` is the
distance to the nearest real sample. A frame outside the log's coverage keeps its
reconstructed UTC clock with a null pose. Gimbal backends fill `MNT` differently:
the converter prefers each axis' reported angle, falls back to the demanded angle
(so a held pitch command is used when the actual is not logged), and prefers
vehicle-relative yaw, converting earth-referenced yaw with the vehicle yaw. The
chosen source per axis is recorded in each frame's `gimbal_pose_source`. This
needs `pymavlink`. Requires filenames or modification times that already sit on
the same absolute UTC clock as the log; it does not resample frames.

`--gimbal-source siat` uses the `SIAT` attitude logged by `SIYI_control.lua`
instead of `MNT`. With a servo mount (`MNT1_TYPE=1`) `MNT` is only the demand and
misses gimbal moves commanded directly from the GCS, while `SIAT` is measured.
`--gimbal-yaw-offset DEGREES` is subtracted from the `SIAT` yaw for gimbals whose
reported yaw zero is not the vehicle nose; the offset is recorded in
`gimbal_pose_source`.

`--klv` also embeds a MISB ST 0601.8 local set per frame (the same tag subset as
the camera's MPEG-TS writer) as a second block addition, BlockAddID 3 with
BlockAddIDType `KLVA`. FFmpeg exposes only the last block addition of a block, so
the `apcg.thermal.v1` JSON is written last and remains what FFmpeg/PyAV readers see;
the KLV is for Matroska-aware readers. The viewer uses the APCG JSON.
`--update-metadata` regenerates the KLV whenever the input archive has it.

`--tlog FLIGHT.tlog` adds SIYI measurements from `NAMED_VALUE_FLOAT`: `CROLL`,
`CPITCH`, `CYAW` are degrees, with level roll/pitch and vehicle-relative yaw, and
take priority over dataflash `MNT` (including demanded angles). The sender's yaw
sign is already converted by the SIYI driver; the converter does not negate it.
`CYAW` carries the same yaw zero as `SIAT`; no yaw offset is applied to it.
Position, velocity and vehicle attitude from `GLOBAL_POSITION_INT` / `ATTITUDE`
fill missing dataflash fields, so `--tlog` can also be used without `--bin`.
Timestamp matching uses the tlog's reception UTC. Named values often reuse an
older `ATTITUDE.time_boot_ms`, and aircraft reboots invalidate a single boot-time
offset. Reception timestamps retain transport delay; this is not hardware exposure
synchronisation.

The snapshot's `telemetry.named_values` contains `TMIN`, `TMAX` (degrees Celsius),
`SIYI_LIDR` and the SIYI module's `RFND` (slant range in metres). Each entry is
null when unavailable, otherwise it contains `value`, `unit`, `valid`, `age_ms`,
`sample_utc_us`, `method` and `source` (log, message, name, system/component IDs and
clock basis). Temperatures and range hold the most recent actual measurement;
they are not interpolated. Zero/negative lidar distances are retained with
`valid=false`. A simultaneously logged `TMIN > TMAX` is flagged invalid while
preserving its value: older SIYI readers can report negative temperatures as
unsigned values around 655 C. No undocumented correction is applied to the log.
These measurements remain separate from `minimum_c`/`maximum_c`, which describe
the raw frame's pixels using its stored temperature scale.

`--max-telemetry-gap SECONDS` defaults to 2. Longer gaps are not interpolated.
Gimbal angles can use a nearest measurement within half that interval at a gap's
edge; their `gimbal_pose_source` records the method, sender, age and sample UTC
per axis. Angles otherwise interpolate between samples from the same sender,
following the shortest arc. Scalar named measurements expire after the full
interval. Missing pose fields remain null; increasing the limit trades temporal
accuracy for coverage.

For an existing archive, update telemetry without decoding/re-encoding any video:

```sh
python3 tools/thermal_to_video.py --update-metadata old.mkv with-telemetry.mkv \
    --bin FLIGHT.bin --tlog flight1/flight.tlog
```

The update preserves encoded FFV1 packets, playback and capture timestamps,
pixel checksums and original file metadata. Existing valid vehicle telemetry is
retained when `--bin` is omitted, with tlog data filling missing fields. A complete
single-track converter archive with its frame count is required; the output must
not exist. The final report counts frames with each pose/measurement available
(invalid measurements are excluded).

`--extract --metadata` additionally writes a matching `.json` for each `.bin`.
Extraction also accepts recordings of the new camera stream; without original
filenames, files are named by frame ID. Camera-stream files lack the archive's
source checksums and expected frame count; FFV1 decoding/CRC and range checks
still apply. The converter handles raw pixels and file timestamps, and does not
import any external telemetry sidecar files.

Run the converter regressions with `python3 tests/test_thermal_to_video.py`.

## Camera recordings to MPEG-TS with KLV

`video_to_ts.py` remuxes an H.264/H.265 recording (e.g. a SIYI SD card MP4) to
MPEG-TS with a MISB ST 0601 KLV set per video frame, reconstructed from an
ArduPilot dataflash log by the same code as `thermal_to_video.py --bin`. Video
packets are copied, not re-encoded. The layout matches the camera's MISB
recorder (`camera_app/src/recording/misb_ts.cpp`): video PID 0x101, synchronous
metadata on PID 0x102 (stream_type 0x15, ST 1402 descriptors, one AU cell with
the video frame's PTS), which the web viewer reads as frame telemetry.

```sh
python3 tools/video_to_ts.py Rec_0006.mp4 Rec_0006.ts --bin 00000019.BIN --gimbal-source siat
```

SIYI recordings carry no creation time, so the UTC of the first frame defaults
to the file modification time (when recording stopped) minus the video
duration; this depends on the camera clock and on copies preserving mtime.
`--start-utc 2024-11-06T23:47:08.9Z` sets it explicitly and `--time-offset`
adjusts either. `--hfov` defaults to 84.5 degrees, SIYI's published ZT30
wide-lens value; use the lens actually recorded. Frames outside the log's
coverage or in a gimbal log gap keep the fields that are available. Run the
regressions with `python3 tests/test_video_to_ts.py`.
