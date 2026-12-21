#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "apcam/network.h"
#include "apcam/target.h"
#include "apcam/APC_Config.h"
#ifdef CAMERA_APP_ZT30_DEV
#include "apcam/APC_ZT30_Config.h"
#endif

#include <ctype.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static_assert(sizeof(((struct ca_config *)0)->upload_folder) == APCAM_UPLOAD_FOLDER_SIZE,
              "ca_config.upload_folder and APCAM_UPLOAD_FOLDER_SIZE must agree");

#define CONFIG_LINE_MAX 512U

static char *trim(char *text)
{
    char *end;

    while (isspace((unsigned char)*text)) text++;
    end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return text;
}

void ca_config_defaults(struct ca_config *config)
{
    if (config == NULL) return;
    memset(config, 0, sizeof(*config));
    memcpy(config->timezone, APCAM_DEFAULT_TIMEZONE, sizeof(APCAM_DEFAULT_TIMEZONE));
    config->photo_scope = (enum ca_photo_scope)APCAM_DEFAULT_PHOTO_SCOPE;
#if APCAM_HAVE_VIDEO_BITRATE
    config->main_bitrate_kbps = APCAM_DEFAULT_MAIN_BITRATE_KBPS;
#endif
#if APCAM_HAVE_SUB_BITRATE
    config->sub_bitrate_kbps = APCAM_DEFAULT_SUB_BITRATE_KBPS;
#endif
#if APCAM_HAVE_VIDEO_FRAME_RATE
    config->main_frame_rate = APCAM_FRAME_RATE;
#endif
    config->orientation = (enum ca_mount_orientation)APCAM_DEFAULT_ORIENTATION;
    config->uart_protocol = CA_UART_NONE;
    config->thermal_palette = CA_PALETTE_WHITE_HOT;
    config->thermal_gain = CA_THERMAL_GAIN_HIGH;
    config->autorecord = CA_AUTORECORD_DISABLED;
    config->lidar = CA_LIDAR_WHEN_ARMED;
    config->survey.lens = APCAM_HAVE_THERMAL ? 0 : 1;
    config->survey.pattern = CA_SURVEY_BOTH;
    config->survey.overlap = 50;
    config->survey.fore_pct = 50;
    config->survey.aft_pct = 50;
    config->survey.side_pct = 0;
    config->survey.burst = 1;
    config->survey.burst_ms = 100;
    config->survey.dwell_ms = 1200;
    config->survey.settle_ms = 200;
    config->survey.error_cd = 100;
    config->survey.rate_cd = 100;
    config->survey.terrain_ms = 3000;
    config->survey.terrain_m = 500;
    config->survey.terrain_tol = 25;
    config->survey.min_speed = 5;
    config->survey.turn_deg = 15;
    config->survey.aim = CA_SURVEY_AIM_ROWS;
    config->detect.gap = 32;
    config->detect.allow = CA_DETECT_CAPPED;
    config->detect.rate_hz = 5;
    config->detect.lost_ms = 3000;
    config->detect.radius_m = 20;
    config->optical_flow.enabled = false;
    config->optical_flow.max_tilt_deg = 10;
    config->optical_flow.gimbal_check = true;
    config->raw_stream_fps = 5;
    config->raw_record_fps = 5;
    config->main_resolution = (enum ca_video_resolution)APCAM_DEFAULT_MAIN_RESOLUTION;
    config->sub_resolution = (enum ca_video_resolution)APCAM_DEFAULT_SUB_RESOLUTION;
    config->recording_resolution = (enum ca_video_resolution)APCAM_DEFAULT_RECORDING_RESOLUTION;
    config->main_codec = APCAM_TARGET == APCAM_TARGET_MT11 ? CA_VIDEO_H265 : CA_VIDEO_H264;
    config->recording_codec = config->main_codec;
    config->sub_codec = CA_VIDEO_H264;
    config->video_telemetry_format = CA_DEFAULT_VIDEO_TELEMETRY;
    config->brightness = 50;
    config->saturation = 50;
    config->contrast = 50;
    config->exposure_compensation = 0;
    config->iso = CA_ISO_AUTO;
    config->shutter = CA_SHUTTER_AUTO;
    config->metering = CA_METERING_AVERAGE;
    config->white_balance = CA_WB_AUTO;
    config->position_targeting = APCAM_DEFAULT_POSITION_TARGETING;
    config->gimbal_vehicle_state = true;
    config->osd_recording = !APCAM_HAVE_OVERLAY_RECORDING_SELECT;
    config->tracking_method = CA_TRACK_RATE;
    for (auto &lens : config->calibration) lens.focal = 10000;
    config->mavlink_system_id = APCAM_DEFAULT_SYSTEM_ID;
    config->mavlink_camera_component_id = 100U; /* MAV_COMP_ID_CAMERA */
    config->mavlink_tcp_port = APCAM_DEFAULT_MAVLINK_PORT;
    config->mavlink_udp_port = APCAM_DEFAULT_MAVLINK_PORT;
    config->support.mavlink_port = 10001U;
    config->support.signing_link_id = 1U;
    config->support.video1_port = 0U;
    config->support.video2_port = 0U;
    strcpy(config->main_alias, APCAM_DEFAULT_MAIN_ALIAS);
    strcpy(config->sub_alias, APCAM_DEFAULT_SUB_ALIAS);
    strcpy(config->support.video1_name, "video1");
    strcpy(config->support.video2_name, "video2");
    strcpy(config->support.video3_name, "Raw Thermal (16-bit)");
    strcpy(config->support.network_interface, APCAM_DEFAULT_NETWORK_INTERFACE);
    strcpy(config->network.interface, APCAM_DEFAULT_NETWORK_INTERFACE);
    config->upload_service = CA_UPLOAD_SERVICE_GDRIVE;
    config->upload_what = CA_UPLOAD_WHAT_BOTH;
    config->upload_mode = CA_UPLOAD_MODE_DISABLED;
    config->upload_after = CA_UPLOAD_AFTER_KEEP;
    config->upload_low_space_percent = 20;
    config->upload_scan_minutes = 5;
#ifdef CAMERA_APP_ZT30_DEV
    config->thermal_hfov_cd = (unsigned)(APCAM_LENS3_FOV_H*100+.5f);
    // Omitted keys use implemented native defaults. Explicit legacy values
    // remain parseable and are normalized separately at application startup.
    APC_ZT30_Config::effective(*config);
#endif
}

const char *ca_mount_orientation_name(enum ca_mount_orientation orientation)
{
    if (orientation == CA_MOUNT_UPRIGHT) return "upright";
    if (orientation == CA_MOUNT_INVERTED) return "inverted";
    return "auto";
}

const char *ca_uart_protocol_name(enum ca_uart_protocol protocol)
{
    if (protocol == CA_UART_SIYI) return "siyi";
    if (protocol == CA_UART_MAVLINK) return "mavlink";
    return "none";
}

/* Indexed by enum ca_video_resolution. */
static const struct {
    const char *name;
    unsigned width, height;
} video_resolutions[] = {
    {"1280x720", 1280U, 720U},   {"1920x1080", 1920U, 1080U}, {"3840x2160", 3840U, 2160U},
    {"2560x1440", 2560U, 1440U}, {"960x540", 960U, 540U},     {"854x480", 854U, 480U},
    {"640x360", 640U, 360U},     {"426x240", 426U, 240U},     {"320x180", 320U, 180U},
};

static size_t video_resolution_index(enum ca_video_resolution resolution)
{
    return (unsigned)resolution < sizeof(video_resolutions) / sizeof(video_resolutions[0])
        ? (size_t)resolution : (size_t)CA_VIDEO_1080P;
}

const char *ca_video_resolution_name(enum ca_video_resolution resolution)
{
    return video_resolutions[video_resolution_index(resolution)].name;
}

void ca_video_resolution_size(enum ca_video_resolution resolution,
                              unsigned *width, unsigned *height)
{
    size_t i = video_resolution_index(resolution);
    if (width != NULL) *width = video_resolutions[i].width;
    if (height != NULL) *height = video_resolutions[i].height;
}

const char *ca_video_codec_name(enum ca_video_codec codec)
{
    return codec == CA_VIDEO_H265 ? "h265" : "h264";
}

const char *ca_thermal_palette_name(enum ca_thermal_palette palette)
{
    const auto *field = APC_Config::find("thermal", "palette");
    if (!field) return "white_hot";
    for (size_t i = 0; i < field->option_count; i++) {
        if (field->options[i].value == (int)palette) return field->options[i].name;
    }
    return "white_hot";
}

const char *ca_photo_scope_name(enum ca_photo_scope scope)
{
    return scope == CA_PHOTO_SCOPE_ALL ? "all" : "thermal";
}

static int read_config(struct ca_config *config, FILE *file, bool stored,
                       char *error, size_t error_size)
{
    char line[CONFIG_LINE_MAX];
    char section[64] = "";
    unsigned line_number = 0U;
    bool seen[APC_Config::count()] = {false};
    struct ca_config parsed;

    parsed = *config;

    while (fgets(line, sizeof(line), file) != NULL) {
        char *text;
        char *equals;
        size_t length;

        line_number++;
        length = strlen(line);
        if (length != 0U && line[length - 1U] != '\n' && !feof(file)) {
            snprintf(error, error_size, "line %u is too long", line_number);
            errno = EINVAL;
            goto fail;
        }
        text = trim(line);
        if (*text == '\0' || *text == '#' || *text == ';') continue;
        if (*text == '[') {
            char *close = strchr(text + 1, ']');
            char *name;
            if (close == NULL || *trim(close + 1) != '\0') {
                snprintf(error, error_size, "line %u has an invalid section", line_number);
                errno = EINVAL;
                goto fail;
            }
            *close = '\0';
            name = trim(text + 1);
            if (*name == '\0' || strlen(name) >= sizeof(section)) {
                snprintf(error, error_size, "line %u has an invalid section name", line_number);
                errno = EINVAL;
                goto fail;
            }
            memcpy(section, name, strlen(name) + 1U);
            continue;
        }
        equals = strchr(text, '=');
        if (equals == NULL) {
            snprintf(error, error_size, "line %u is not key=value", line_number);
            errno = EINVAL;
            goto fail;
        }
        *equals = '\0';
        char *key = trim(text);
        char *value = trim(equals + 1);
        size_t value_length = strlen(value);
        if (value_length >= 2U && value[0] == '"' &&
            value[value_length - 1U] == '"') {
            value[value_length - 1U] = '\0';
            value = strcmp(section, "support_proxy") == 0 ? value + 1 : trim(value + 1);
        }

        for (size_t i = 0; i < APC_Config::count();
             i++) {
            const APC_Config::Field *field = &APC_Config::fields()[i];
            if (strcmp(section, field->section) != 0 ||
                strcmp(key, field->key) != 0) continue;
            // Older C11 configs accepted auto and always used the upright image.
#if APCAM_TARGET == APCAM_TARGET_C11
            const char *setting = !strcmp(section, "mount") && !strcmp(key, "orientation") &&
                                  !strcmp(value, "auto") ? "upright" : value;
#else
            const char *setting = value;
#endif
            if (stored) setting = APC_Config::stored_value(section, key, setting);
            if (seen[i] || !APC_Config::assign(parsed, *field, setting)) {
                snprintf(error, error_size,
                         "line %u has an invalid or duplicate %s",
                         line_number, field->key);
                errno = EINVAL;
                goto fail;
            }
            seen[i] = true;
            break;
        }
        /* Unknown keys are retained by the web editor and ignored here. This
         * permits newer configurations to be used with an older binary. */
    }
    if (ferror(file)) {
        snprintf(error, error_size, "read failed: %s", strerror(errno));
        goto fail;
    }
    if (!APC_Config::support_valid(&parsed.support)) {
        snprintf(error, error_size, "SupportProxy needs a host, distinct enabled video ports, stream names and a passphrase when signing is enabled");
        errno = EINVAL;
        goto fail;
    }
    /* New Network keys take precedence even when explicitly empty. Legacy
     * proxy network settings retain their old enabled-only behavior until saved. */
#ifndef CAMERA_APP_ZT30_DEV
    if (parsed.support.enabled) {
        for (size_t i = 0; i < APC_Config::count(); i++) {
            const APC_Config::Field *f = &APC_Config::fields()[i];
            if (seen[i] || strcmp(f->section, "network")) continue;
            const char *legacy = !strcmp(f->key, "interface") ? parsed.support.network_interface :
                !strcmp(f->key, "secondary_address") ? parsed.support.network_address :
                !strcmp(f->key, "gateway") ? parsed.support.network_gateway : NULL;
            if (legacy) snprintf((char *)&parsed + f->offset, f->size, "%s", legacy);
        }
    }
#endif
    if (parsed.vpn.enabled && !parsed.vpn.network_id[0]) {
        snprintf(error, error_size, "VPN needs a 16-digit ZeroTier network ID");
        errno = EINVAL;
        goto fail;
    }
    if (!apcam_network_valid(parsed.network.primary_address, parsed.network.secondary_address, parsed.network.gateway)) {
        snprintf(error, error_size, "Network needs distinct host addresses and a gateway reachable through either configured subnet");
        errno = EINVAL;
        goto fail;
    }
    if ((parsed.video1_uri[0] && !apcam_video_uri_valid(parsed.video1_uri)) ||
        (parsed.video2_uri[0] && !apcam_video_uri_valid(parsed.video2_uri)) ||
        (parsed.video3_uri[0] && !apcam_video_uri_valid(parsed.video3_uri))) {
        snprintf(error, error_size, "A video URI must be blank or an rtsp://, rtsps://, http:// or https:// URI of at most 159 characters");
        errno = EINVAL;
        goto fail;
    }

    if (!apcam_uart_device_override_valid(parsed.uart_device_override)) {
        snprintf(error, error_size, "Gimbal link must be blank, a /dev serial device, udp://IPv4:PORT or tcp://IPv4:PORT");
        errno = EINVAL;
        goto fail;
    }
    if (!apcam_upload_folder_valid(parsed.upload_folder)) {
        snprintf(error, error_size, "Upload folder must be blank or a folder name without a colon or a leading / or -");
        errno = EINVAL;
        goto fail;
    }
    *config = parsed;
    return 0;

fail:
    return -1;
}

int ca_config_load(struct ca_config *config, const char *path,
                   char *error, size_t error_size)
{
    if (!config || !path || !*path) { errno = EINVAL; return -1; }
    FILE *file = fopen(path, "r");
    if (!file) {
        const int saved_errno = errno;
        snprintf(error, error_size, "Cannot read configuration: %s", strerror(saved_errno));
        errno = saved_errno;
        return -1;
    }
    int result = read_config(config, file, true, error, error_size);
    int saved_errno = errno;
    fclose(file);
    errno = saved_errno;
    return result;
}

#ifdef CAMERA_APP_ZT30_DEV
int ca_config_parse(struct ca_config *config, const char *text, size_t length,
                    char *error, size_t error_size)
{
    if (!config || !text || !length || memchr(text, 0, length)) {
        snprintf(error, error_size, "Configuration is empty or contains NUL bytes");
        errno = EINVAL; return -1;
    }
    FILE *file = fmemopen((void *)text, length, "r");
    if (!file) return -1;
    int result = read_config(config, file, false, error, error_size);
    int saved_errno = errno;
    fclose(file);
    errno = saved_errno;
    return result;
}
#endif

static const APC_Config::Field *param_field(size_t index)
{
    for (size_t i = 0; i < APC_Config::count(); i++) {
        if (APC_Config::fields()[i].param_name == NULL) continue;
        if (index-- == 0U) return &APC_Config::fields()[i];
    }
    return NULL;
}

size_t ca_config_param_count(void)
{
    size_t count = 0U;
    for (size_t i = 0; i < APC_Config::count(); i++) {
        if (APC_Config::fields()[i].param_name != NULL) count++;
    }
    return count;
}

const char *ca_config_param_name(size_t index)
{
    const APC_Config::Field *field = param_field(index);
    return field != NULL ? field->param_name : NULL;
}

int ca_config_param_find(const char *name)
{
    for (size_t i = 0; i < ca_config_param_count(); i++) {
        if (strcmp(name, ca_config_param_name(i)) == 0) return (int)i;
    }
    return -1;
}

bool ca_config_param_is_bool(size_t index)
{
    const APC_Config::Field *field = param_field(index);
    return field && field->kind == APC_Config::Kind::Bool;
}

bool ca_config_param_is_degrees(size_t index)
{
    const auto *field = param_field(index);
    return field && field->kind == APC_Config::Kind::Degrees;
}

size_t ca_config_param_options(size_t index, const struct ca_config_option **options,
                                int *minimum, int *maximum)
{
    const APC_Config::Field *field = param_field(index);
    *options = field ? field->options : NULL;
    *minimum = field ? field->minimum : 0;
    *maximum = field ? (field->kind == APC_Config::Kind::Bool ? 1 : field->maximum) : 0;
    return field ? field->option_count : 0;
}

double ca_config_param_get(const struct ca_config *config, size_t index)
{
    const APC_Config::Field *field = param_field(index);
    if (field == NULL) return 0;
    const uint8_t *source = (const uint8_t *)config + field->offset;
    if (field->kind == APC_Config::Kind::Bool) {
        bool value;
        memcpy(&value, source, sizeof(value));
        return value ? 1 : 0;
    }
    if (field->kind == APC_Config::Kind::Uint) {
        unsigned value;
        memcpy(&value, source, sizeof(value));
        return (int)value;
    }
    int value;
    memcpy(&value, source, sizeof(value));
    return field->kind == APC_Config::Kind::Degrees ? value / 100.0 : value;
}

static const APC_Config::Field *calibration_id_field(const APC_Config::Field &field)
{
    if (strcmp(field.section, "calibration")) return nullptr;
    const char *suffix = strchr(field.key, '_');
    if (!suffix || !strcmp(suffix, "_id")) return nullptr;
    char key[24];
    snprintf(key, sizeof(key), "%.*s_id", int(suffix - field.key), field.key);
    return APC_Config::find(field.section, key);
}

int ca_config_calibration_id_index(size_t index)
{
    const auto *field = param_field(index);
    const auto *id = field ? calibration_id_field(*field) : nullptr;
    return id ? ca_config_param_find(id->param_name) : -1;
}

/* Replace only the requested key, retaining comments, unknown settings and
 * edits made by the web UI since startup. Rename prevents a partial INI from
 * being observed by readers if power is lost during the write. */
static int save_field(const char *path, const APC_Config::Field *field,
                       const char *value, const APC_Config::Field *clear_id)
{
    FILE *input = fopen(path, "r");
    FILE *output = NULL;
    char *temporary = NULL;
    char *line = NULL;
    size_t capacity = 0U;
    bool in_section = false, written = false, key_present = false;
    struct stat st;
    int result = -1;
    if (input == NULL && errno != ENOENT) return -1;
    /* INI sections may repeat. Locate the key before inserting a missing
     * one, or an earlier partial section could create a duplicate key. */
    while (input != NULL && getline(&line, &capacity, input) >= 0) {
        char *text = trim(line);
        if (*text == '[') {
            char *close = strchr(text + 1, ']');
            if (close != NULL) *close = '\0';
            in_section = close != NULL &&
                         strcmp(trim(text + 1), field->section) == 0;
        } else if (in_section && *text != '#' && *text != ';') {
            char *equals = strchr(text, '=');
            if (equals != NULL) {
                *equals = '\0';
                if (strcmp(trim(text), field->key) == 0) key_present = true;
            }
        }
    }
    int fd;
    if (input != NULL && (ferror(input) || fseek(input, 0, SEEK_SET) != 0)) goto done;
    in_section = false;
    if (asprintf(&temporary, "%s.XXXXXX", path) < 0) goto done;
    fd = mkstemp(temporary);
    if (fd < 0) goto done;
    output = fdopen(fd, "w");
    if (output == NULL) { close(fd); goto done; }
    if (input != NULL && fstat(fileno(input), &st) == 0 &&
        fchmod(fd, st.st_mode & 0777) < 0) goto done;
    while (input != NULL && getline(&line, &capacity, input) >= 0) {
        char *copy = strdup(line);
        if (copy == NULL) goto done;
        char *text = trim(copy);
        if (*text == '[') {
            if (in_section && !written && !key_present) {
                fprintf(output, "%s = %s\n", field->key, value);
                written = true;
            }
            char *close = strchr(text + 1, ']');
            if (close != NULL) *close = '\0';
            in_section = close != NULL &&
                         strcmp(trim(text + 1), field->section) == 0;
        } else if (in_section && *text != '#' && *text != ';') {
            char *equals = strchr(text, '=');
            if (equals != NULL) {
                *equals = '\0';
                if (clear_id && !strcmp(trim(text), clear_id->key)) {
                    fprintf(output, "%s = 0\n", clear_id->key);
                    free(copy);
                    continue;
                }
                if (strcmp(trim(text), field->key) == 0) {
                    fprintf(output, "%s = %s\n", field->key, value);
                    written = true;
                    free(copy);
                    continue;
                }
            }
        }
        free(copy);
        fputs(line, output);
        /* Ensure a missing final newline cannot join an appended setting. */
        if (*line != '\0' && line[strlen(line) - 1U] != '\n') fputc('\n', output);
    }
    if (input != NULL && ferror(input)) goto done;
    if (!written) {
        if (!in_section) fprintf(output, "\n[%s]\n", field->section);
        fprintf(output, "%s = %s\n", field->key, value);
    }
    if (ferror(output) || fflush(output) != 0 || fsync(fileno(output)) < 0) goto done;
    if (fclose(output) != 0) { output = NULL; goto done; }
    output = NULL;
    if (rename(temporary, path) < 0) goto done;
    result = 0;
done: {
        int saved_errno = errno;
        if (input != NULL) fclose(input);
        if (output != NULL) fclose(output);
        if (temporary != NULL) unlink(temporary);
        free(temporary);
        free(line);
        errno = saved_errno;
        return result;
    }
}

// Use the same range checks and canonical INI representation for live and saved writes.
static const char *parameter_text(const APC_Config::Field &field, double value, char (&number)[32])
{
    if (!isfinite(value)) return nullptr;
    if (field.kind == APC_Config::Kind::Degrees) {
        // Reject out-of-range values before rounding to the recording precision.
        if (value < field.minimum || value > field.maximum) return nullptr;
        // Firmware that stored integer angles can still read "0".
        const double rounded = std::round(value * 100) / 100;
        if (rounded == 0) return "0";
        snprintf(number, sizeof(number), "%.2f", rounded);
        return number;
    }
    if (value < INT32_MIN || value > INT32_MAX || value != trunc(value)) return nullptr;
    const int selected = (int)value;
    if (field.kind == APC_Config::Kind::Enum) {
        for (size_t i = 0; i < field.option_count; i++) {
            if (field.options[i].value == selected) return field.options[i].name;
        }
        return nullptr;
    }
    if (field.kind == APC_Config::Kind::Bool)
        return selected == 0 ? "false" : selected == 1 ? "true" : nullptr;
    snprintf(number, sizeof(number), "%d", selected);
    return number;
}

int ca_config_param_save(struct ca_config *config, const char *path,
                          size_t index, double value)
{
    const APC_Config::Field *field = param_field(index);
#ifdef CAMERA_APP_ZT30_DEV
    if (field && !APC_ZT30_Config::editable(*field)) { errno = ENOTSUP; return -1; }
#endif
    char number[32], error[160];
    const char *text = field ? parameter_text(*field, value, number) : nullptr;
    if (!text) { errno = EINVAL; return -1; }
    struct ca_config updated;
    ca_config_defaults(&updated);
    if (ca_config_load(&updated, path, error, sizeof(error)) < 0 && errno != ENOENT) {
        return -1;
    }
    const double previous = ca_config_param_get(&updated, index);
    if (!APC_Config::assign(updated, *field, text) || !APC_Config::support_valid(&updated.support)) {
        errno = EINVAL;
        return -1;
    }
    const auto *clear_id = previous != ca_config_param_get(&updated, index) ? calibration_id_field(*field) : nullptr;
    if (clear_id) APC_Config::assign(updated, *clear_id, "0");
    if (save_field(path, field, text, clear_id) < 0) return -1;
    *config = updated;
    return 0;
}

/* The photo size and the video bitrate travel with the image settings to the
 * media backend, which applies them while running. */
#if APCAM_HAVE_PHOTO_RESOLUTION
#define PHOTO_FIELDS(X) X(photo_resolution)
#else
#define PHOTO_FIELDS(X)
#endif
/* the native ZT30 applies its bitrate at start-up only */
#if APCAM_HAVE_VIDEO_BITRATE && !defined(CAMERA_APP_ZT30_DEV)
#define ENCODER_FIELDS(X) X(main_bitrate_kbps)
#else
#define ENCODER_FIELDS(X)
#endif
#define IMAGE_FIELDS(X) X(brightness) X(saturation) X(contrast) X(exposure_compensation) \
    X(iso) X(shutter) X(metering) X(white_balance) PHOTO_FIELDS(X) ENCODER_FIELDS(X)

bool ca_config_image_equal(const struct ca_config *a, const struct ca_config *b)
{
#define SAME(field) if (a->field != b->field) return false;
    IMAGE_FIELDS(SAME)
#undef SAME
    return true;
}

void ca_config_copy_image(struct ca_config *destination, const struct ca_config *source)
{
#define COPY(field) destination->field = source->field;
    IMAGE_FIELDS(COPY)
#undef COPY
}

int ca_config_param_assign(struct ca_config *config, size_t index, double value)
{
    const APC_Config::Field *field = param_field(index);
#ifdef CAMERA_APP_ZT30_DEV
    if (field && !APC_ZT30_Config::editable(*field)) { errno = ENOTSUP; return -1; }
#endif
    char number[32];
    const char *text = field ? parameter_text(*field, value, number) : nullptr;
    struct ca_config updated = *config;
    if (!text || !APC_Config::assign(updated, *field, text) || !APC_Config::support_valid(&updated.support)) {
        errno = EINVAL;
        return -1;
    }
    if (ca_config_param_get(&updated, index) != ca_config_param_get(config, index)) {
        const auto *id = calibration_id_field(*field);
        if (id) APC_Config::assign(updated, *id, "0");
    }
    *config = updated;
    return 0;
}
