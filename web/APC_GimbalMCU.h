// Gimbal MCU status and settings. The pages and scripts use these same routes.
// Messages are defined in apcam/gimbal_mcu_link.h; fields in README.md.
#include "../include/apcam/gimbal_mcu_link.h"

struct gimbal_error {
    int result, status;
    const char *reason, *code;
    string_id text;
};

static const gimbal_error &gimbal_error_for(int result)
{
    static const gimbal_error errors[] = {
        {-ENODEV, 503, "Service Unavailable", "unavailable", S_GIMBAL_E_UNAVAILABLE},
        {-ENOTCONN, 503, "Service Unavailable", "stale", S_GIMBAL_E_STALE},
        {-ETIMEDOUT, 504, "Gateway Timeout", "no_answer", S_GIMBAL_E_NO_ANSWER},
        {-ENOENT, 404, "Not Found", "unknown_parameter", S_GIMBAL_E_UNKNOWN},
        {-ERANGE, 400, "Bad Request", "out_of_range", S_GIMBAL_E_RANGE},
        {-EINVAL, 400, "Bad Request", "invalid_value", S_GIMBAL_E_VALUE},
        {-EROFS, 409, "Conflict", "read_only", S_GIMBAL_E_READ_ONLY},
        {-EBUSY, 409, "Conflict", "busy", S_GIMBAL_E_BUSY},
        {-EEXIST, 409, "Conflict", "request_reused", S_GIMBAL_E_REUSED},
        {-EIO, 500, "Internal Server Error", "not_saved", S_GIMBAL_E_NOT_SAVED},
        {-EHOSTDOWN, 503, "Service Unavailable", "camera_unavailable", S_E_CAMERA_NOT_RUNNING},
        {-EPERM, 403, "Forbidden", "csrf", S_CSRF_INVALID},
        {-EBADMSG, 400, "Bad Request", "invalid_request", S_GIMBAL_E_REQUEST},
    };
    for (const gimbal_error &error : errors)
        if (error.result == result) return error;
    return gimbal_error_for(-EIO);
}

static void json_text(APC_StringBuffer &json, const char *text)
{
    json.append("\"");
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') json.appendf("\\%c", *p);
        else if (*p < 32) json.appendf("\\u%04x", *p);
        else json.append_n((const char *)p, 1);
    }
    json.append("\"");
}

// The shortest decimal which reads back as the same value.
static void json_float(APC_StringBuffer &json, float value)
{
    char text[32];
    for (int digits = 6; digits <= 9; digits++) {
        snprintf(text, sizeof(text), "%.*g", digits, (double)value);
        if (strtof(text, nullptr) == value) break;
    }
    json.append(text);
}

static void send_gimbal_json(int fd, int status, const char *reason, APC_StringBuffer &json)
{
    json.append("}\n");
    send_response(fd, status, reason, "application/json; charset=utf-8",
                  json.data(), json.size(), "Cache-Control: no-store\r\n");
}

// 0, or a negative errno. The camera app answers only once the MCU has.
static int gimbal_exchange(apcam_gmcu_ipc &packet)
{
    apcam_gmcu_ipc reply{};
    char error[256];
    packet.magic = APCAM_GMCU_IPC_MAGIC;
    const timeval timeout = packet.action == APCAM_GMCU_IPC_STATUS ? timeval{0, 500000} : timeval{5, 0};
    if (!local_exchange(&packet, &reply, sizeof(reply), timeout, error, sizeof(error))) return -EHOSTDOWN;
    if (reply.magic != packet.magic || reply.action != packet.action) return -EHOSTDOWN;
    packet = reply;
    return reply.result;
}

static const char *freshness(uint32_t age_ms)
{
    return age_ms == UINT32_MAX ? "unavailable" : age_ms <= APCAM_GMCU_FRESH_MS ? "fresh" : "stale";
}

static void json_name(APC_StringBuffer &json, const char *key, const char *const *names, size_t count,
                      unsigned value, bool known)
{
    json.appendf(",\"%s\":", key);
    if (!known) json.append("null");
    else if (value < count) json.appendf("\"%s\"", names[value]);
    else json.append("\"unknown\"");
}

static void json_age(APC_StringBuffer &json, const char *key, uint32_t age_ms)
{
    if (age_ms == UINT32_MAX) json.appendf("\"%s\":null", key);
    else json.appendf("\"%s\":%" PRIu32, key, age_ms);
}

// Stock firmware answers only this public query. Zero means it gave no version.
static bool stock_gimbal_version(char *text, size_t size)
{
    const timeval timeout = {0, 350000};
    uint8_t reply[16];
    size_t length = 0;
    const int fd = open_camera_api_socket(&timeout);
    if (fd < 0) return false;
    const bool ok = vendor_siyi_exchange(fd, 0x7503U, 0x01U, nullptr, 0U, reply, sizeof(reply), &length) &&
                    length >= 8 && (reply[4] || reply[5] || reply[6]);
    close(fd);
    if (ok) snprintf(text, size, "%u.%u.%u", reply[6], reply[5], reply[4]);
    return ok;
}

static void send_gimbal_status(int fd)
{
    static const char *const states[] = {"boot", "checks", "ready", "active", "fault", "update_pending"};
    static const char *const modes[] = {"hold", "angle", "rate", "recenter"};
    static const char *const owners[] = {"none", "camera", "vehicle", "web", "diagnostic"};
    static const char *const healths[] = {"unknown", "ok", "degraded", "failed"};
    // Gimbal::Fault order
    static const char *const faults[] = {
        "config", "time_reversed", "time_early", "deadline_missed", "sample_future", "sample_reversed",
        "sample_stale", "axis_invalid", "non_finite", "out_of_travel", "overspeed", "drive", "control",
        "opposed", "stalled", "tracking", "sensor_mismatch", "overload", "uncalibrated",
    };
    // Gimbal::Command_Result order
    static const char *const refusals[] = {
        "none", "accepted", "not_active", "bad_source", "future", "expired", "replayed", "bad_lifetime",
        "lease_held", "bad_mode", "bad_frame", "bad_axes", "bad_target", "no_attitude", "no_heading",
    };
    static const char *const stops[] = {"none", "disarmed", "no_sender", "fault", "update"};
    static const char *const controls[] = {"none", "web", "survey"};
    APC_StringBuffer json;
    apcam_gmcu_ipc reply{};
    reply.action = APCAM_GMCU_IPC_STATUS;
    const bool running = gimbal_exchange(reply) == 0;
    if (!running) {
        reply = {};
        reply.status_age_ms = reply.pose_age_ms = UINT32_MAX;
    }
    const bool known = reply.status_age_ms != UINT32_MAX;
    const apcam_gmcu_status &status = reply.status;
    json.appendf("{\"csrf\":\"%s\",\"camera_running\":%s,\"camera_version\":", csrf_token, running ? "true" : "false");
    json_text(json, CA_FIRMWARE_VERSION);
    json.append(",\"camera_git_hash\":");
    json_text(json, CA_FIRMWARE_GIT_HASH);
    char version[32];
    json.append(",\"gimbal_version\":");
    if (known) json_text(json, status.version);
    else if (running && stock_gimbal_version(version, sizeof(version))) json_text(json, version);
    else json.append("null");
    json.appendf(",\"freshness\":\"%s\",", freshness(reply.status_age_ms));
    json_age(json, "age_ms", reply.status_age_ms);
    json_name(json, "state", states, 6, status.state, known);
    json_name(json, "mode", modes, 4, status.mode, known && status.mode != 255);
    json_name(json, "control_owner", owners, 5, status.owner, known);
    json_name(json, "camera_control", controls, 3, reply.camera_control, running);
    json_name(json, "health", healths, 4, status.health, known);
    json_name(json, "refusal", refusals, 15, status.flags >> APCAM_GMCU_REFUSAL_SHIFT, known);
    json.appendf(",\"yielding\":%s", !known ? "null" : status.flags & APCAM_GMCU_REDUCED ? "true" : "false");
    json_name(json, "stop_reason", stops, 5, status.stop_reason, known);
    // False for firmware without the message. Stock firmware sends a pose but no status. Else null.
    json.appendf(",\"motors_off_supported\":%s", known ? (status.flags & APCAM_GMCU_HAS_DISARM ? "true" : "false") :
                 running && reply.pose_age_ms <= APCAM_GMCU_FRESH_MS ? "false" : "null");
    json.appendf(",\"motors_latched_off\":%s", !known ? "null" : reply.motors_latched ? "true" : "false");
    json.append(",\"faults\":");
    if (known) {
        const char *separator = "";
        json.append("[");
        for (unsigned bit = 0; bit < 32; bit++) {
            if (!(status.faults & (UINT32_C(1) << bit))) continue;
            if (bit < sizeof(faults) / sizeof(faults[0])) json.appendf("%s\"%s\"", separator, faults[bit]);
            else json.appendf("%s\"bit_%u\"", separator, bit);
            separator = ",";
        }
        json.appendf("],\"boot_id\":%" PRIu32 ",\"uptime_ms\":%" PRIu32, status.boot_id, status.uptime_ms);
    } else {
        json.append("null,\"boot_id\":null,\"uptime_ms\":null");
    }
    json.appendf(",\"pose\":{\"freshness\":\"%s\",", freshness(reply.pose_age_ms));
    json_age(json, "age_ms", reply.pose_age_ms);
    if (reply.pose_age_ms != UINT32_MAX) {
        constexpr double tenths = 1800.0 / M_PI;
        json.appendf(",\"roll_deg\":%.1f,\"pitch_deg\":%.1f,\"yaw_deg\":%.1f}",
                     lround(reply.roll * tenths) / 10.0, lround(reply.pitch * tenths) / 10.0,
                     lround(reply.yaw * tenths) / 10.0);
    } else {
        json.append(",\"roll_deg\":null,\"pitch_deg\":null,\"yaw_deg\":null}");
    }
    send_gimbal_json(fd, 200, "OK", json);
}

static void append_gimbal_parameter(APC_StringBuffer &json, const apcam_gmcu_param &param)
{
    json.append("{\"name\":");
    json_text(json, param.name);
    json.appendf(",\"type\":\"%s\",\"value\":", param.type == 1 ? "integer" : "float");
    json_float(json, param.value);
    json.append(",\"default\":");
    json_float(json, param.default_value);
    json.append(",\"min\":");
    json_float(json, param.minimum);
    json.append(",\"max\":");
    json_float(json, param.maximum);
    json.append(",\"unit\":");
    json_text(json, param.unit);
    json.appendf(",\"writable\":%s}", param.writable ? "true" : "false");
}

static void append_gimbal_error(APC_StringBuffer &json, const gimbal_error &error)
{
    json.appendf("\"error\":\"%s\",\"message\":", error.code);
    json_text(json, T(error.text));
}

static void send_gimbal_parameters(int fd)
{
    APC_StringBuffer json;
    apcam_gmcu_ipc status{};
    status.action = APCAM_GMCU_IPC_STATUS;
    int result = gimbal_exchange(status);
    if (!result && status.status_age_ms == UINT32_MAX) result = -ENODEV;
    json.append("{\"available\":true,\"error\":null,\"parameters\":[");
    for (unsigned i = 0; !result && i < status.status.param_count; i++) {
        apcam_gmcu_ipc packet{};
        packet.action = APCAM_GMCU_IPC_READ;
        packet.param.index = (uint8_t)i;
        result = gimbal_exchange(packet);
        if (result) break;
        if (i) json.append(",");
        append_gimbal_parameter(json, packet.param);
    }
    json.append("]");
    if (!result) {
        send_gimbal_json(fd, 200, "OK", json);
        return;
    }
    const gimbal_error &error = gimbal_error_for(result);
    json.reset();
    json.append("{\"available\":false,");
    append_gimbal_error(json, error);
    json.append(",\"parameters\":[]");
    // Stock firmware has no settings to offer: that is an answer, not a failure.
    if (result == -ENODEV) send_gimbal_json(fd, 200, "OK", json);
    else send_gimbal_json(fd, error.status, error.reason, json);
}

static void send_gimbal_failure(int fd, int result, const apcam_gmcu_param *param = nullptr)
{
    const gimbal_error &error = gimbal_error_for(result);
    APC_StringBuffer json;
    json.append("{\"ok\":false,");
    append_gimbal_error(json, error);
    if (param) {
        json.append(",\"parameter\":");
        append_gimbal_parameter(json, *param);
    }
    send_gimbal_json(fd, error.status, error.reason, json);
}

// Releases the motors, whoever is in control. Success means that the MCU said they are off.
// It is never retried here or by the page beyond the camera app's attempts for this one request.
static void switch_gimbal_motors_off(int fd, const char *peer)
{
    static const gimbal_error errors[] = {
        {-ENODEV, 503, "Service Unavailable", "unsupported", S_GIMBAL_OFF_OLD},
        {-EOPNOTSUPP, 503, "Service Unavailable", "unsupported", S_GIMBAL_OFF_OLD},
        {-ENOTCONN, 503, "Service Unavailable", "stale", S_GIMBAL_OFF_LOST},
        {-EBUSY, 409, "Conflict", "busy", S_GIMBAL_OFF_PENDING},
        {-EHOSTDOWN, 503, "Service Unavailable", "camera_unavailable", S_E_CAMERA_NOT_RUNNING},
    };
    static const gimbal_error unconfirmed = {-ETIMEDOUT, 504, "Gateway Timeout", "no_answer", S_GIMBAL_OFF_NO_ANSWER};
    apcam_gmcu_ipc packet{};
    packet.action = APCAM_GMCU_IPC_DISARM;
    int result = gimbal_exchange(packet);
    if (result == -ENODEV) {  // no status was ever received: old firmware, or no gimbal at all
        apcam_gmcu_ipc status{};
        status.action = APCAM_GMCU_IPC_STATUS;
        if (gimbal_exchange(status) || status.pose_age_ms > APCAM_GMCU_FRESH_MS) result = -ENOTCONN;
    }
    APC_StringBuffer json;
    if (!result) {
        log_message("gimbal motors switched off by %s", peer);
        json.append("{\"ok\":true,\"confirmed\":true");
        send_gimbal_json(fd, 200, "OK", json);
        return;
    }
    const gimbal_error *error = &unconfirmed;
    for (const gimbal_error &item : errors)
        if (item.result == result) error = &item;
    log_message("gimbal motors were not confirmed off for %s: %s", peer, error->code);
    json.append("{\"ok\":false,");
    append_gimbal_error(json, *error);
    send_gimbal_json(fd, error->status, error->reason, json);
}

static void save_gimbal_parameter(int fd, const APC_HTTPRequest *request, const char *peer)
{
    size_t length = 0;
    char *number = form_value(request, "request", &length);
    char *name = form_value(request, "name", &length);
    char *value = form_value(request, "value", &length);
    apcam_gmcu_ipc packet{};
    packet.action = APCAM_GMCU_IPC_WRITE;
    int result = 0;
    if (!number || !name || !value || !*number || strlen(number) > 10 ||
        strspn(number, "0123456789") != strlen(number) || !*name || strlen(name) > APCAM_GMCU_NAME) {
        result = -EBADMSG;
    } else {
        const unsigned long long id = strtoull(number, nullptr, 10);
        char *end;
        errno = 0;
        packet.value = strtof(value, &end);
        if (!id || id > UINT32_MAX) result = -EBADMSG;
        else if (end == value || *end || isspace((unsigned char)*value) || errno || !isfinite(packet.value)) result = -EINVAL;
        packet.request = (uint32_t)id;
        snprintf(packet.param.name, sizeof(packet.param.name), "%s", name);
    }
    if (!result) result = gimbal_exchange(packet);
    if (result) {
        // param.type is only meaningful once the MCU described the setting
        const bool described = result == -ERANGE || result == -EINVAL || result == -EROFS || result == -EIO;
        log_message("gimbal setting %s was not saved for %s: %s", name ? name : "", peer, gimbal_error_for(result).code);
        send_gimbal_failure(fd, result, described && packet.result == result ? &packet.param : nullptr);
    } else {
        APC_StringBuffer json;
        log_message("gimbal setting %s saved for %s%s", name, peer, packet.unchanged ? " (unchanged)" : "");
        json.appendf("{\"ok\":true,\"request\":%" PRIu32 ",\"changed\":%s,\"parameter\":",
                     packet.request, packet.unchanged ? "false" : "true");
        append_gimbal_parameter(json, packet.param);
        send_gimbal_json(fd, 200, "OK", json);
    }
    free(number); free(name); free(value);
}
