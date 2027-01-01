# <img src="assets/camera-gimbal.svg" alt="" width="40" height="40"> AP_CameraGimbal

AP_CameraGimbal is an firmware for camera/gimbal devices. It provides
MAVLink Camera Protocol v2, MAVLink Gimbal Protocol v2 and vendor
specific protocol implementations, with camera-specific hardware
isolated behind backends.

The following hardware is currently supported:
 - SIYI MT11
 - SIYI A8-mini
 - SIYI ZR10
 - SIYI ZT30 (application updates for cameras with the AP launchers installed)
 - SkyDroid C11 (draft media port and SITL camera, see [C11 build and installation](packaging/c11/README.md))
 - XFRobot Z1-Mini
 - Raspberry Pi CM4 with an IMX477 CSI camera and CADDX gimbal (see [`packaging/rpi_libcam_caddx/README.md`](packaging/rpi_libcam_caddx/README.md))

Adding support for new hardware is usually fairly straight forward.

The firmware also supports operation as SITL (software in the loop)
for all supported cameras, including:

 - emulation of the gimbal controls
 - emulation of the web interface and camera controls
 - support for synthesised live video based on ESRI satellite data draped over terrain data

Key features of the firmware:
 - integrated comprehsive on-camera web server for configuration and
   monitoring
 - rich set of MAVLink2 camera and gimbal controls
 - support for camera specific features via XML camera definition
   files
 - support for RGB, thermal and zoom lenses
 - support for integrated lidars
 - support for lat/lon/alt targetting within the camera
 - comprehsive CI feature testing
 - support for the ArduPilot SupportProxy for MAVLink and video
   proxying
 - on-camera logging for analysis and diagnosing issues

## Repository layout

- `camera_app/` contains the camera service, reusable protocol and media code,
  backend interface, tests and detailed configuration documentation.
- `camera_app/src/backends/` contains the camera-specific MT11, A8, ZR10, Z1-Mini and Raspberry Pi backends.
- [`gimbal_mcu/`](gimbal_mcu/README.md) contains an experimental C11 axis controller and A8 mechanical simulation with offline PID tuning.
  See the [portable controller spec](docs/gimbal-mcu.md) and [machine-readable build plan](docs/gimbal-mcu-plan.json).
- `web/` contains the shared administration and live-view service.
- `packaging/` and `tools/` contain camera-specific installation and package
  builders.
- `tools/GaussianSplat/` builds 3D Gaussian splats and georeferenced thermal maps from the
  cameras' recordings, with a static browser viewer; examples at
  https://uav.tridgell.net/Splats/ (see
  [`tools/GaussianSplat/README.md`](tools/GaussianSplat/README.md)).
- `sitl/` contains the host simulator used for local development and CI.
- `tests/` contains end-to-end ArduPilot integration tests.
- `lua/` contains the legacy ArduPilot SIYI control script.

## Quick start

Build and run the host simulation and its integration tests:

```sh
git submodule update --init --recursive
make dependencies
make sitl-test
make sitl-run
# Or exercise the A8 backend in both mounting orientations:
make sitl-test CAMERA=a8
make sitl-run CAMERA=a8
```

The submodule provides the MAVLink message definitions and pymavlink; builds
generate the camera application's MAVLink C bindings from them as needed.

The simulation exposes the web interface on `http://127.0.0.1:8081/`, SIYI on
TCP/UDP 37260, MAVLink on TCP/UDP 16001, and RTSP on port 8554. Existing
runtime configurations retain their saved ports. See
[`sitl/README.md`](sitl/README.md) for prerequisites, endpoints and overrides.

Run the camera application's host tests with:

```sh
make -C camera_app test
```

The MT11 target build requires an AArch64 cross compiler, the SS928 V2.0.2.2
B090 MPP tree and minimp4. Their locations can be supplied with
`CROSS_COMPILE`, `SS928_MPP_ROOT` and `MINIMP4_ROOT`:

```sh
make mt11 \
    SS928_MPP_ROOT=/path/to/ss928-mpp \
    MINIMP4_ROOT=/path/to/minimp4
```

See [`camera_app/README.md`](camera_app/README.md) for camera features,
configuration, protocol support and deployment, and [`web/README.md`](web/README.md)
for the administration interface. Pinned external source and license details
are recorded in [`THIRD_PARTY.md`](THIRD_PARTY.md).

## SkyDroid C13 application overlay (HW 1.0.0)

Install the host libpng development headers. The build sets up the shared
ARMv7 uClibc cross compiler on first use.
From the repository root run:

```sh
make -j4 c13
```

The build produces `build/c13/C13-hw1.0.0-app.c13` for the web UI.
The first install also needs a boot hook and recovery utilities. Prepare the files
on the workstation using a copy of the target camera's original launcher:

```sh
python3 tools/build_c13_overlay.py --output build/c13/C13-hw1.0.0-app.c13 \
    --launcher /path/to/DVP-RkLunch.sh --install-dir build/c13/first-install
```

The output contains the proposed `/oem/apcam-update` directory and the replacement
for `/oem/usr/bin/DVP-RkLunch.sh`. The launcher starts stock networking and telnet
before handing off to the overlay. On port 22 Dropbear accepts the Linux root
password (the factory credential on stock units) or a public key. An existing
RAM setup needs its `authorized_keys` and Ed25519 host key migrated into
`/oem/apcam-settings/` when provisioning. The web UI defaults to **admin / ardupilot** on first install.

The Status page stages an update alongside the active package. Reboot to activate
it. Once the web server is listening and the camera app reports ready, the update
becomes the active package automatically. If startup fails before activation,
reboot via SSH or telnet to return to the previous package. Application updates
preserve settings, host identity and recovery services. The flash must fit both application packages, the independent tools
and space for settings. On a HW 1.0.0 unit running stock 0.3.0, the installed
overlay delivered RGB and thermal video after reboot, accepted a web update,
restored the active version after a failed startup, and automatically activated
a working update. Stock telnet and both SSH login methods worked after installation.

In **Parameters → Video**, the C13 offers 720p or 1080p RGB and a fixed
640×512 thermal stream. Each stream has its own H.264/H.265 codec and bitrate.
Recordings use the same encoders. Use **Save and restart** for encoder changes
and **Save** for live RGB brightness, contrast and saturation adjustments.
H.265 browser preview requires native HEVC playback. H.264 is the default.
The thermal stream contains the displayed thermal image. The Sensors page
reports the frame's minimum and maximum temperatures.

The C13 uses the stock Ethernet bridge `br0`. In **Parameters → Network**, set
the primary address, optional secondary address and gateway as on the MT11.
Leaving the addresses and gateway empty preserves the stock network setup.
For a static network that needs DNS, provision `/oem/apcam-settings/resolv.conf`
with the LAN resolver. The overlay boot hook uses it when the base OS has not
supplied a resolver. Existing installations need the updated boot hook for this
setting.

C13 builds include optional NFSv4.0 media storage by default. Build with
`make c13 NFS=0` to omit it. To enable the mount, enter a server URL such as
`nfs://192.168.1.10/media` in **Parameters → Network → NFS server URL**, save,
and reboot the camera. Use a trailing slash for the server's NFSv4 root export.
With an empty URL, the camera uses microSD. A configured URL selects NFS
for media even with a card inserted. The card remains mounted at its stock path.
If the server starts later, the camera waits in the background until the export
accepts writes. Automatic recording then starts if enabled. Clear the URL and
reboot to return to microSD.

## Release packages

Build the hardware installation packages with:

```sh
python3 tools/install_build_environment.py
make -j10 release
# Or build just the camera being tested, into build/:
make -j10 a8
```

Builds support parallel compilation, including multiple camera targets in one
invocation, for example `make -j10 sitl CAMERA=all`.
Shared generated inputs are prepared before the camera builds start. Recursive
builds, including the thermal codecs, share the same job limit; CI uses eight
jobs. Release packages are published one camera at a time, with parallel
compilation inside each build. Run `make clean` separately before a clean build;
`make -j10 clean mt11` would delete files while they are being compiled.
Both `make clean` and `make -f tools/dev.mk sitl-clean` preserve downloaded
dependencies and toolchains.

`make help` lists the top-level targets: one per camera (`a8`, `mt11`, `zr10`,
`zt30`, `z1mini`) writing the same package as `make release` into `build/`,
plus `release`, `sitl`, `sitl-run`, `sitl-test`, `dependencies` and `clean`.
Tests, hardware probes and other developer targets are in `tools/dev.mk` and
run as `make -f tools/dev.mk <target>`.

Output defaults to short progress messages such as `Compiling main.cpp` and
`Linking camera-app`. Compiler diagnostics and test output remain visible. Add
`VERBOSE=1` to any Make invocation to see the full commands, for example
`make -j10 release VERBOSE=1`.

The output is `release/<version>/`, where `<version>` is the latest reachable
`vX.y` or `vX.y.z` tag (for example, `v1.0.1`). Checkpoint tags such as
`post-refactor` are ignored.

### Release version

The version is an input to packaging: a release tag on the commit, or `MT11_VERSION=vX.Y.Z` on the
command line (`make a8 MT11_VERSION=vX.Y.Z`), which wins. Whoever makes the release chooses it: raise
it for every published package, and never reuse a number for other contents. The build does not make one up.

- It must be `vX.Y` or `vX.Y.Z`, each part 0 to 255 and not all zero, as the SIYI reply has one byte each.
  The camera targets and `make release` stop otherwise.
- ArduPilot's SIYI driver ignores a camera version of 0.0.0 and the mount then never becomes healthy, which
  fails its pre-arm check. Any other version is accepted. For an A8 (hardware ID starting `73`) it warns below 0.2.1.
- Builds without a version still work for development (`make -C camera_app`, `make sitl`). They say that they
  report 0.0.0. Give `MT11_VERSION` to test one with ArduPilot.

Camera folders include the vendor: `SIYI_A8`, `SIYI_MT11`, `SIYI_ZR10`, `SIYI_ZT30` and
`XFRobot_Z1-Mini` (for example, `release/v1.0/SIYI_A8/`).

ZT30 releases contain `SIYI_ZT30_UpgradeSD.bin` for microSD installation and
AP web updates. Build it with `make release RELEASE_TARGETS=ZT30`. SD installs
require a **FAT32** card; exFAT cannot install firmware. SD installs
replace the customer filesystem; web updates stage only the embedded application
bundle and preserve settings. Older web versions need one bridge update built
with `make zt30`. The retained runtime libraries are pinned under
`packaging/zt30/platform`; they are checked during the build and web update,
and are not replaced. See [`packaging/zt30/APP_BUNDLE.md`](packaging/zt30/APP_BUNDLE.md)
for compatibility and installation details.
Native parameter behavior, FOV assumptions and hardware limits are described in
[`packaging/zt30/NATIVE_SETTINGS.md`](packaging/zt30/NATIVE_SETTINGS.md).

## Adding camera support

Backends live below `camera_app/src/backends/<camera>/` and implement the
interfaces declared in `camera_app/include/camera_app/backend.h` and
`camera_app/include/camera_app/media.h`. Keep transport-neutral SIYI, MAVLink,
recording and streaming functionality in their existing common directories.

Add the backend name and its target objects to `camera_app/Makefile`, then add
a SITL model and end-to-end tests for public camera and gimbal behaviour. Put
device installers and reviewed platform inputs below `packaging/<camera>/`;
do not add complete vendor update bundles, vendor applications, captures or
reverse-engineering notes.

## MT11 firmware packages

Choose a [release version](#release-version), then run:

```sh
make mt11 MT11_VERSION=vX.Y.Z
```

New packages default both the web and root passwords to `ardupilot`. Override
`MT11_WEB_PASSWORD` and `MT11_ROOT_PASSWORD` for a production camera, or set
`MT11_ROOT_PASSWORD_HASH_FILE` to supply a pre-generated root verifier.

With the default dependency paths, this target fetches and verifies the pinned
SS928 MPP and minimp4 sources automatically. It also builds static AArch64
`rsync`, `strace`, `ltrace`, `tcpdump`, Dropbear and `dropbearkey` utilities for
`/app/bin`. Dropbear starts on TCP port 22 and permits root password login;
SSH forwarding is disabled. Set both `SS928_MPP_ROOT` and `MINIMP4_ROOT` to
use existing source trees instead.

## License

AP_CameraGimbal is licensed under the GNU General Public License version 3.
See [`COPYING.txt`](COPYING.txt) for the complete license text. Device-specific
third-party binary inputs are documented separately in
[`THIRD_PARTY.md`](THIRD_PARTY.md).

VPN on ZT30 and MT11 is configured under Parameters → Network and defaults off.
See [VPN setup and build notes](packaging/vpn/README.md).
