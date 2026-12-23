#ifndef APCAM_TARGET_H
#define APCAM_TARGET_H
#include "target_ids.h"
#ifndef APCAM_TARGET
#error "Set APCAM_TARGET in the build (for example APCAM_TARGET_MT11)"
#endif
#if APCAM_TARGET == APCAM_TARGET_MT11
#include "target_mt11.h"
#elif APCAM_TARGET == APCAM_TARGET_C13
#include "target_c13.h"
#elif APCAM_TARGET == APCAM_TARGET_ZT30
#include "target_zt30.h"
#elif APCAM_TARGET == APCAM_TARGET_A8
#include "target_a8.h"
#elif APCAM_TARGET == APCAM_TARGET_ZR10
#include "target_zr10.h"
#elif APCAM_TARGET == APCAM_TARGET_Z1_MINI
#include "target_z1mini.h"
#elif APCAM_TARGET == APCAM_TARGET_RPI_LIBCAM_CADDX
#include "target_rpi_libcam_caddx.h"
#elif APCAM_TARGET == APCAM_TARGET_C11
#include "target_c11.h"
#else
#error "Unsupported APCAM_TARGET"
#endif
#ifndef SOC_TEMPERATURE_FORMAT
#define SOC_TEMPERATURE_FORMAT SocTemperatureFormat::Millidegrees
#endif
#define APCAM_HAVE_SIYI (APCAM_VENDOR_PROTOCOL == APCAM_PROTOCOL_SIYI)
#if APCAM_HAVE_SIYI && !defined(CAMERA_APP_ZT30_RAM)
#define APCAM_HAVE_PRIVATE_RATE 1
#else
#define APCAM_HAVE_PRIVATE_RATE 0
#endif
#define APCAM_HAVE_XFROBOT (APCAM_VENDOR_PROTOCOL == APCAM_PROTOCOL_XFROBOT)
// MT11 forwards vehicle attitude to its gimbal, so the mount offset matters.
#define APCAM_HAVE_MOUNT_CALIBRATION (APCAM_TARGET == APCAM_TARGET_MT11)
#ifndef APCAM_HAVE_SITL
#define APCAM_HAVE_SITL 1
#endif
/* Targets whose gimbal link is optional set this to 1: without a gimbal
 * the camera advertises no gimbal component (ca_backend_has_gimbal()). */
#ifndef APCAM_GIMBAL_OPTIONAL
#define APCAM_GIMBAL_OPTIONAL 0
#endif
/* Targets with selectable photo sizes (needing a sensor mode switch) set this
 * to 1 and define APCAM_PHOTO_{BINNED,FULL}_{WIDTH,HEIGHT,NAME}. */
#ifndef APCAM_HAVE_PHOTO_RESOLUTION
#define APCAM_HAVE_PHOTO_RESOLUTION 0
#endif
/* Targets with a selectable recording resolution (REC_RESOLUTION, offered on the
 * web page). Targets that record the stream they serve set this to 0 and record
 * at the main stream's resolution. */
#ifndef APCAM_HAVE_RECORDING_RESOLUTION
#define APCAM_HAVE_RECORDING_RESOLUTION 1
#endif
#ifndef APCAM_HAVE_EXPOSURE_CONTROLS
#define APCAM_HAVE_EXPOSURE_CONTROLS 1
#endif
#ifndef APCAM_HAVE_SUB_BITRATE
#define APCAM_HAVE_SUB_BITRATE 0
#endif
/* Main stream encoder settings. A target opts in to each separately:
 *   APCAM_HAVE_VIDEO_BITRATE     VIDEO_MAIN_KBPS    ([stream.main] bitrate_kbps)
 *   APCAM_HAVE_VIDEO_FRAME_RATE  VIDEO_MAIN_FPS     ([stream.main] frame_rate)
 * The settings are in struct ca_config as main_bitrate_kbps and main_frame_rate.
 * To adopt one, define its flag, then have the backend read the value where it
 * opens its encoder instead of a fixed rate (the Pi backend does this in
 * rpi_libcam/media.cpp). Both are saved in the ini and applied after a restart,
 * except that a backend can apply a new bitrate while running by acting on it in
 * apply_image(); also add VIDEO_MAIN_KBPS to camera_definition.cpp so ground
 * stations see it as a live setting. A target with a separate sub stream adds the
 * same pair for it. The defaults are APCAM_DEFAULT_MAIN_BITRATE_KBPS and
 * APCAM_FRAME_RATE, which is also the highest frame rate offered.
 * A backend with its own bitrate rule (for example by resolution) can define
 * APCAM_MAIN_BITRATE_MIN_KBPS and APCAM_DEFAULT_MAIN_BITRATE_KBPS as 0, meaning
 * automatic: it then applies its rule when the setting is 0. */
#ifndef APCAM_HAVE_VIDEO_BITRATE
#define APCAM_HAVE_VIDEO_BITRATE 0
#endif
#ifndef APCAM_HAVE_VIDEO_FRAME_RATE
#define APCAM_HAVE_VIDEO_FRAME_RATE 0
#endif
#ifndef APCAM_DEFAULT_MAIN_BITRATE_KBPS
#define APCAM_DEFAULT_MAIN_BITRATE_KBPS 4096
#endif
#ifndef APCAM_MAIN_BITRATE_MIN_KBPS
#define APCAM_MAIN_BITRATE_MIN_KBPS 1000
#endif
#ifndef APCAM_MAIN_BITRATE_MAX_KBPS
#define APCAM_MAIN_BITRATE_MAX_KBPS 20000
#endif
#ifndef APCAM_MAIN_FPS_MIN
#define APCAM_MAIN_FPS_MIN 5
#endif
/* Targets on a host OS which owns networking set this to 0. */
#ifndef APCAM_HAVE_VPN
#define APCAM_HAVE_VPN 0
#endif

#ifndef APCAM_DEFAULT_NETWORK_INTERFACE
#define APCAM_DEFAULT_NETWORK_INTERFACE "eth0"
#endif
#ifndef APCAM_HAVE_NETWORK_CONFIG
#define APCAM_HAVE_NETWORK_CONFIG 1
#endif
/* Targets whose gimbal link can be set in the configuration (RPi only) set this to 1. */
#ifndef APCAM_HAVE_UART_DEVICE_OVERRIDE
#define APCAM_HAVE_UART_DEVICE_OVERRIDE 0
#endif
#ifndef APCAM_MEDIA_ROOT
#define APCAM_MEDIA_ROOT "/mnt"
#endif
/* Targets with flow or image tracking frames set APCAM_HAVE_FLOW_FRAMES to 1.
 * They may set APCAM_HAVE_OPTICAL_FLOW to 1; their simulators have it. */
#ifndef APCAM_HAVE_FLOW_FRAMES
#define APCAM_HAVE_FLOW_FRAMES 0
#endif
#ifndef APCAM_HAVE_OPTICAL_FLOW
#if APCAM_HAVE_FLOW_FRAMES && (defined(CAMERA_APP_SITL) || defined(MT11_WEB_SITL))
#define APCAM_HAVE_OPTICAL_FLOW 1
#else
#define APCAM_HAVE_OPTICAL_FLOW 0
#endif
#elif APCAM_HAVE_OPTICAL_FLOW && !APCAM_HAVE_FLOW_FRAMES
#error "This target has no frames for optical flow"
#endif
#ifndef APCAM_LOG_ROOT
#define APCAM_LOG_ROOT "/mnt/logs"
#endif
/* Keep the camera listener separate from sim_vehicle/MAVProxy GCS outputs. */
#define APCAM_DEFAULT_MAVLINK_PORT 16001
/* CADDX reports a commanded pose, unavailable until its first command. */
#ifndef APCAM_GIMBAL_FEEDBACK_IS_TARGET
#define APCAM_GIMBAL_FEEDBACK_IS_TARGET 0
#endif
#ifndef APCAM_TRACKING_RATE_I
#define APCAM_TRACKING_RATE_I 0.0f
#endif
#ifndef APCAM_TRACKING_MIN_PITCH_RATE
#define APCAM_TRACKING_MIN_PITCH_RATE 0.0f
#endif
#ifndef APCAM_TRACKING_MIN_YAW_RATE
#define APCAM_TRACKING_MIN_YAW_RATE 0.0f
#endif
#ifndef APCAM_PRIVATE_RATE_MIN_RATE
#define APCAM_PRIVATE_RATE_MIN_RATE 0.0f
#endif
#ifndef APCAM_SIM_OPTICAL_ZOOM_STEP
#define APCAM_SIM_OPTICAL_ZOOM_STEP 0.0f
#endif
#if defined(CAMERA_APP_ZT30_RAM)
#define APCAM_CAL_LENSES(X)
#define APCAM_HAVE_CALIBRATION 0
#else
#define APCAM_HAVE_CALIBRATION 1
#if APCAM_TARGET == APCAM_TARGET_MT11 || APCAM_TARGET == APCAM_TARGET_ZT30
#define APCAM_CAL_LENSES(X) X(W, wide, CA_CAL_WIDE) X(Z, zoom, CA_CAL_ZOOM) X(T, thermal, CA_CAL_THERMAL)
#elif APCAM_TARGET == APCAM_TARGET_ZR10
#define APCAM_CAL_LENSES(X) X(Z, zoom, CA_CAL_ZOOM)
#else
#define APCAM_CAL_LENSES(X) X(W, wide, CA_CAL_WIDE)
#endif
#endif

/* Some modules retain zoom independently from the selected RGB source. */
#ifndef APCAM_ZOOM_SELECTS_LENS
#define APCAM_ZOOM_SELECTS_LENS 1
#endif
#ifndef APCAM_DEFAULT_RGB_LENS
#define APCAM_DEFAULT_RGB_LENS 0
#endif
#ifndef APCAM_LENS1_DIGITAL_ZOOM_MAX
#define APCAM_LENS1_DIGITAL_ZOOM_MAX (!APCAM_HAVE_ZOOM || (APCAM_HAVE_OPTICAL_ZOOM && APCAM_NUM_LENSES == 1) ? 1.0f : APCAM_ZOOM_MAX)
#endif
#ifndef APCAM_LENS2_DIGITAL_ZOOM_MAX
#define APCAM_LENS2_DIGITAL_ZOOM_MAX 1.0f
#endif
#ifndef APCAM_LENS2_FOV_MODEL
#define APCAM_LENS2_FOV_MODEL APCAM_FOV_FOCAL_LENGTH
#endif
#ifndef APCAM_LENS2_FOV_H_TELE
#define APCAM_LENS2_FOV_H_TELE 0.0f
#endif
#ifndef APCAM_LENS3_DIGITAL_ZOOM_MAX
#define APCAM_LENS3_DIGITAL_ZOOM_MAX 1.0f
#endif
/* String forms for configuration defaults; numeric IDs remain stable. */
#define APCAM_RESOLUTION_NAME(value) ((value) == APCAM_RES_720P ? "1280x720" : \
    (value) == APCAM_RES_1080P ? "1920x1080" : (value) == APCAM_RES_1440P ? "2560x1440" : \
    (value) == APCAM_RES_540P ? "960x540" : (value) == APCAM_RES_480P ? "854x480" : \
    (value) == APCAM_RES_360P ? "640x360" : (value) == APCAM_RES_240P ? "426x240" : \
    (value) == APCAM_RES_180P ? "320x180" : "3840x2160")
#define APCAM_STRING_VALUE_(value) #value
#define APCAM_STRING_VALUE(value) APCAM_STRING_VALUE_(value)
/* A fixed thermal video stream need not expose module controls or calibrated
 * temperature data (for example the initial native ZT30 backend). */
/* Reports CAMERA_THERMAL_RANGE (minimum and maximum temperature). */
#ifndef APCAM_HAVE_THERMAL_RANGE
#define APCAM_HAVE_THERMAL_RANGE APCAM_HAVE_THERMAL
#endif
#ifndef APCAM_HAVE_RAW_THERMAL
#define APCAM_HAVE_RAW_THERMAL APCAM_HAVE_THERMAL
#endif
#ifndef APCAM_HAVE_THERMAL_PALETTE
#define APCAM_HAVE_THERMAL_PALETTE APCAM_HAVE_THERMAL
#endif
/* The thermal module has a selectable gain. */
#ifndef APCAM_HAVE_THERMAL_GAIN
#define APCAM_HAVE_THERMAL_GAIN 0
#endif
#ifndef APCAM_HAVE_THERMAL_VIDEO
#define APCAM_HAVE_THERMAL_VIDEO APCAM_HAVE_THERMAL
#endif
/* Targets that can upload photos and recordings to a cloud service set this to
 * 1, and the default locations of the credentials file (in rclone's format) and
 * of the PEM bundle of CA certificates the service must chain to. */
#ifndef APCAM_HAVE_UPLOAD
#define APCAM_HAVE_UPLOAD 0
#endif
/* 1 when the CA certificates are built into camera-app (no file to install; see tools/embed_ca.py). */
#ifndef APCAM_UPLOAD_EMBED_CA
#define APCAM_UPLOAD_EMBED_CA 0
#endif
#ifndef APCAM_UPLOAD_CA_FILE
#define APCAM_UPLOAD_CA_FILE ""
#endif
#ifndef APCAM_RCLONE_CONFIG
#define APCAM_RCLONE_CONFIG ""
#endif
#endif
