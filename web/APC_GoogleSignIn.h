#pragma once
// Google Drive sign-in on the Cloud Upload tab, included by APC_Upload.h.
//
// The camera uses Google's sign-in for devices without a keyboard (OAuth 2.0 device authorization, RFC 8628):
//   1. POST /upload-google-start: the camera asks Google for a code, and the page shows it with Google's address.
//   2. The user opens that address on any phone or computer, enters the code and allows access.
//   3. POST /upload-google-poll, from the page every few seconds: the camera asks Google whether the user has allowed
//      it. Once they have, it stores the token in the credentials file, in the same section and form the uploader
//      already reads (client_id, client_secret and a token holding a refresh_token).
// Google's device code stays on the camera, in a file beside the credentials; the page sees only the short code.
// Each request is its own process, so that file also carries the state from one request to the next, and a lock on
// it keeps two pages (or two tabs) from asking Google at once.
#include "../include/apcam/cloud_clients.h"
#include "../camera_app/include/camera_app/https.h"
#include "../camera_app/src/upload/upload_util.h"
#if APCAM_UPLOAD_EMBED_CA
#include "build/upload_ca_bundle.h" /* upload_embedded_ca, made by tools/embed_ca.py */
#endif

#include <sys/file.h>

#define GOOGLE_DEVICE_GRANT "urn:ietf:params:oauth:grant-type:device_code"
#define GOOGLE_REPLY_BYTES 8192

static bool google_sign_in_available(void)
{
    return APCAM_GOOGLE_CLIENT_ID[0] != '\0' && APCAM_GOOGLE_CLIENT_SECRET[0] != '\0';
}

static void google_state_path(char *path, size_t size)
{
    snprintf(path, size, "%s.google-signin", upload_rclone_config_path());
}

static uint64_t google_now_s(void)
{
    return monotonic_ms() / 1000U; /* the same clock in every request's process */
}

/* One form POST to Google's sign-in server. The reply's body is in `body`, NUL-terminated. False with a message in
 * `error` if Google could not be asked or did not answer. */
static bool google_post(const char *path, const char *form, char *body, size_t body_size, int *status,
                        char *error, size_t error_size)
{
    if (!ca_https_clock_plausible()) {
        snprintf(error, error_size, "%s", T(S_GOOGLE_CLOCK));
        return false;
    }
    char host[128];
    snprintf(host, sizeof(host), "%s", APCAM_GOOGLE_AUTH_HOST);
    unsigned port = 443;
    ca_https_options options = {};
    const char *ca_file = getenv("CAMERA_APP_UPLOAD_CA_FILE");
    options.ca_file = ca_file != NULL && *ca_file ? ca_file : APCAM_UPLOAD_CA_FILE;
#if APCAM_UPLOAD_EMBED_CA
    if (options.ca_file[0] == '\0') options.ca_pem = upload_embedded_ca;
#endif
    options.timeout_ms = 15000;
#ifdef CAMERA_APP_UPLOAD_TEST_HOOKS
    /* Only in the test builds, as in the uploader: a local server (CAMERA_APP_UPLOAD_TEST_ENDPOINT=host:port, with
     * CAMERA_APP_UPLOAD_TEST_NAME as the name its certificate carries) stands in for Google. */
    const char *endpoint = getenv("CAMERA_APP_UPLOAD_TEST_ENDPOINT");
    if (endpoint != NULL && strchr(endpoint, ':') != NULL && strlen(endpoint) < sizeof(host)) {
        snprintf(host, sizeof(host), "%s", endpoint);
        *strrchr(host, ':') = '\0';
        port = (unsigned)atoi(strrchr(endpoint, ':') + 1);
        options.server_name = getenv("CAMERA_APP_UPLOAD_TEST_NAME");
    }
#endif
    char reason[192] = "";
    ca_https *connection = ca_https_connect(host, port, &options, reason, sizeof(reason));
    bool ok = false;
    if (connection != NULL) {
        ca_https_req request = {};
        request.method = "POST";
        request.path = path;
        request.headers = "Content-Type: application/x-www-form-urlencoded\r\n";
        request.body = form;
        request.length = strlen(form);
        request.fd = -1;
        ca_https_response response = {};
        response.body = body;
        response.body_capacity = body_size;
        ok = ca_https_request(connection, &request, &response, reason, sizeof(reason)) == CA_HTTPS_OK;
        ca_https_close(connection);
        *status = response.status;
    }
    if (!ok) snprintf(error, error_size, T(S_GOOGLE_UNREACHABLE), reason);
    return ok;
}

/* Appends "&name=value" (no "&" first), percent-encoded. */
static bool google_form_add(char *form, size_t size, size_t *used, const char *name, const char *value)
{
    if (*used > 0) {
        if (*used + 2 > size) return false;
        form[(*used)++] = '&';
        form[*used] = '\0';
    }
    if (!url_encode(form, size, used, name) || *used + 2 > size) return false;
    form[(*used)++] = '=';
    form[*used] = '\0';
    return url_encode(form, size, used, value);
}

/* Google's reason for a refusal, for the page: "invalid_client: The OAuth client was not found." */
static void google_refusal(const char *body, int status, char *error, size_t error_size)
{
    char code[48] = "", description[128] = "", reason[200];
    json_string(body, "error", code, sizeof(code));
    json_string(body, "error_description", description, sizeof(description));
    if (code[0]) snprintf(reason, sizeof(reason), "%s%s%s", code, description[0] ? ": " : "", description);
    else snprintf(reason, sizeof(reason), "HTTP %d", status);
    snprintf(error, error_size, T(S_GOOGLE_FAILED), reason);
}

/* Only characters that are safe anywhere on the page or in the credentials file. */
static bool google_plain(const char *text, const char *allowed)
{
    return text[0] != '\0' && strspn(text, allowed) == strlen(text);
}

static void google_json_text(APC_StringBuffer *out, const char *text)
{
    out->append("\"");
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') out->appendf("\\%c", *p);
        else if (*p < 0x20 || *p == '<' || *p == '>' || *p == '&') out->appendf("\\u%04x", *p);
        else out->append_n((const char *)p, 1);
    }
    out->append("\"");
}

static void google_reply(int fd, const char *state, const char *message, const APC_StringBuffer *extra = NULL)
{
    APC_StringBuffer body;
    body.append("{\"state\":");
    google_json_text(&body, state);
    if (message != NULL && message[0]) {
        body.append(",\"message\":");
        google_json_text(&body, message);
    }
    if (extra != NULL) body.append_n(extra->data(), extra->size());
    body.append("}\n");
    send_response(fd, 200, "OK", "application/json; charset=utf-8", body.data(), body.size(), "Cache-Control: no-store\r\n");
}

/* The sign-in in progress: Google's device code, how often it may be asked, and until when. */
struct google_sign_in_state {
    char device_code[512];
    unsigned interval;
    uint64_t expires, next; /* google_now_s() */
};

static bool google_state_read(int fd, google_sign_in_state *state)
{
    char text[1024];
    const ssize_t length = pread(fd, text, sizeof(text) - 1, 0);
    if (length <= 0) return false;
    text[length] = '\0';
    unsigned long long expires = 0, next = 0;
    const char *code = strstr(text, "\ndevice_code=");
    bool ok = code != NULL &&
              sscanf(text, "interval=%u\nexpires=%llu\nnext=%llu\n", &state->interval, &expires, &next) == 3;
    if (ok) {
        code += strlen("\ndevice_code=");
        const size_t code_length = strcspn(code, "\n");
        ok = code_length > 0 && code_length < sizeof(state->device_code);
        if (ok) {
            memcpy(state->device_code, code, code_length);
            state->device_code[code_length] = '\0';
        }
    }
    state->expires = expires;
    state->next = next;
    secure_zero(text, sizeof(text));
    return ok;
}

static bool google_state_write(int fd, const google_sign_in_state *state)
{
    char text[1024];
    const int length = snprintf(text, sizeof(text), "interval=%u\nexpires=%llu\nnext=%llu\ndevice_code=%s\n", state->interval,
                                (unsigned long long)state->expires, (unsigned long long)state->next, state->device_code);
    const bool ok = length > 0 && length < (int)sizeof(text) && ftruncate(fd, 0) == 0 &&
                    pwrite(fd, text, (size_t)length, 0) == length && fsync(fd) == 0;
    secure_zero(text, sizeof(text));
    return ok;
}

/* Opens and locks the state file; -1 if there is none (and `create` is false) or it cannot be locked. */
static int google_state_open(bool create)
{
    char path[PATH_MAX];
    google_state_path(path, sizeof(path));
    const int fd = open(path, O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0), 0600);
    if (fd >= 0 && flock(fd, LOCK_EX) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Ends the sign-in: the file is removed while still locked, so a waiting request finds it gone. */
static void google_state_finish(int fd)
{
    char path[PATH_MAX];
    google_state_path(path, sizeof(path));
    (void)unlink(path);
    close(fd);
}

/* POST /upload-google-start: a new code for the user to enter. Any sign-in already waiting is replaced. */
static void google_sign_in_start(int fd)
{
    char error[320];
    if (!google_sign_in_available()) {
        google_reply(fd, "failed", T(S_GOOGLE_UNAVAILABLE));
        return;
    }
    char form[512];
    size_t used = 0;
    form[0] = '\0';
    google_form_add(form, sizeof(form), &used, "client_id", APCAM_GOOGLE_CLIENT_ID);
    google_form_add(form, sizeof(form), &used, "scope", APCAM_GOOGLE_DRIVE_SCOPE);
    char *reply = (char *)calloc(1, GOOGLE_REPLY_BYTES);
    int status = 0;
    if (reply == NULL) {
        google_reply(fd, "failed", T(S_OUT_OF_MEMORY));
        return;
    }
    if (!google_post("/device/code", form, reply, GOOGLE_REPLY_BYTES, &status, error, sizeof(error))) {
        log_message("Google sign-in could not start: %s", error);
        google_reply(fd, "failed", error);
        free(reply);
        return;
    }
    google_sign_in_state state = {};
    char user_code[64] = "", url[256] = "";
    double expires_in = 1800, interval = 5;
    const bool found = status == 200 && json_string(reply, "device_code", state.device_code, sizeof(state.device_code)) &&
                       json_string(reply, "user_code", user_code, sizeof(user_code)) &&
                       /* Google says verification_url; the standard says verification_uri. */
                       (json_string(reply, "verification_url", url, sizeof(url)) ||
                        json_string(reply, "verification_uri", url, sizeof(url)));
    json_number(reply, "expires_in", &expires_in);
    json_number(reply, "interval", &interval);
    if (!found) {
        google_refusal(reply, status, error, sizeof(error));
        log_message("Google sign-in could not start: %s", error);
        google_reply(fd, "failed", error);
        free(reply);
        return;
    }
    free(reply);
    if (!google_plain(state.device_code, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/+=") ||
        !google_plain(user_code, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789- ") ||
        strncmp(url, "https://", 8) != 0 ||
        !google_plain(url, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/:?=%")) {
        snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "unexpected reply");
        google_reply(fd, "failed", error);
        return;
    }
    state.interval = interval >= 1 && interval <= 60 ? (unsigned)interval : 5U;
    const uint64_t now = google_now_s();
    state.expires = now + (expires_in >= 60 && expires_in <= 3600 ? (uint64_t)expires_in : 1800U);
    state.next = now + state.interval;
    const int state_fd = google_state_open(true);
    if (state_fd < 0 || !google_state_write(state_fd, &state)) {
        snprintf(error, sizeof(error), T(S_UPLOAD_CRED_FAILED), strerror(errno));
        if (state_fd >= 0) google_state_finish(state_fd);
        secure_zero(&state, sizeof(state));
        google_reply(fd, "failed", error);
        return;
    }
    close(state_fd);
    APC_StringBuffer extra;
    extra.append(",\"code\":");
    google_json_text(&extra, user_code);
    extra.append(",\"url\":");
    google_json_text(&extra, url);
    extra.appendf(",\"interval\":%u", state.interval);
    secure_zero(&state, sizeof(state));
    google_reply(fd, "code", NULL, &extra);
}

/* The credentials file section for the token Google gave, in rclone's form. False if it holds anything that could
 * break the file's lines. */
static bool google_section(const char *reply, char *section, size_t size)
{
    char access[2048], refresh[512];
    double expires_in = 3600;
    const char *token_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/+=";
    bool ok = json_string(reply, "access_token", access, sizeof(access)) &&
              json_string(reply, "refresh_token", refresh, sizeof(refresh)) &&
              google_plain(access, token_chars) && google_plain(refresh, token_chars);
    json_number(reply, "expires_in", &expires_in);
    if (ok) {
        const time_t expiry = time(NULL) + (expires_in > 0 && expires_in < 86400 ? (time_t)expires_in : 3600);
        struct tm utc;
        char when[32] = "";
        if (gmtime_r(&expiry, &utc) != NULL) strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &utc);
        const int length = snprintf(section, size,
                                    "[%s]\ntype = drive\nclient_id = %s\nclient_secret = %s\nscope = drive.file\n"
                                    "token = {\"access_token\":\"%s\",\"token_type\":\"Bearer\",\"refresh_token\":\"%s\",\"expiry\":\"%s\"}\n\n",
                                    UPLOAD_REMOTE_NAME, APCAM_GOOGLE_CLIENT_ID, APCAM_GOOGLE_CLIENT_SECRET, access, refresh, when);
        ok = length > 0 && length < (int)size;
    }
    secure_zero(access, sizeof(access));
    secure_zero(refresh, sizeof(refresh));
    return ok;
}

/* POST /upload-google-poll: has the user allowed access yet? Google is asked no more often than it said. */
static void google_sign_in_poll(int fd, const char *peer)
{
    char error[320];
    const int state_fd = google_state_open(false);
    google_sign_in_state state = {};
    if (state_fd < 0 || !google_state_read(state_fd, &state)) {
        if (state_fd >= 0) google_state_finish(state_fd);
        google_reply(fd, "none", NULL);
        return;
    }
    const uint64_t now = google_now_s();
    if (now >= state.expires) {
        google_state_finish(state_fd);
        secure_zero(&state, sizeof(state));
        google_reply(fd, "failed", T(S_GOOGLE_EXPIRED));
        return;
    }
    if (now < state.next) {
        close(state_fd);
        secure_zero(&state, sizeof(state));
        google_reply(fd, "pending", NULL);
        return;
    }
    char form[1024];
    size_t used = 0;
    form[0] = '\0';
    google_form_add(form, sizeof(form), &used, "client_id", APCAM_GOOGLE_CLIENT_ID);
    google_form_add(form, sizeof(form), &used, "client_secret", APCAM_GOOGLE_CLIENT_SECRET);
    google_form_add(form, sizeof(form), &used, "device_code", state.device_code);
    google_form_add(form, sizeof(form), &used, "grant_type", GOOGLE_DEVICE_GRANT);
    char *reply = (char *)calloc(1, GOOGLE_REPLY_BYTES);
    int status = 0;
    const bool asked = reply != NULL && google_post("/token", form, reply, GOOGLE_REPLY_BYTES, &status, error, sizeof(error));
    secure_zero(form, sizeof(form));
    if (!asked) {
        /* Not answered (no internet just now, say): keep waiting, and say why on the page. */
        state.next = now + state.interval;
        google_state_write(state_fd, &state);
        close(state_fd);
        secure_zero(&state, sizeof(state));
        google_reply(fd, "pending", reply != NULL ? error : T(S_OUT_OF_MEMORY));
        free(reply);
        return;
    }
    char code[48] = "";
    json_string(reply, "error", code, sizeof(code));
    if (status == 200) {
        char section[4096];
        const bool made = google_section(reply, section, sizeof(section));
        secure_zero(reply, GOOGLE_REPLY_BYTES);
        free(reply);
        google_state_finish(state_fd);
        secure_zero(&state, sizeof(state));
        if (!made) {
            snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "unexpected reply");
            google_reply(fd, "failed", error);
            return;
        }
        const bool saved = upload_replace_section(upload_rclone_config_path(), UPLOAD_REMOTE_NAME, section, error, sizeof(error));
        secure_zero(section, sizeof(section));
        if (saved) log_message("signed in to Google Drive from %s", peer);
        else log_message("Google Drive sign-in from %s not saved: %s", peer, error);
        google_reply(fd, saved ? "done" : "failed", saved ? T(S_GOOGLE_DONE) : error);
        return;
    }
    if (!strcmp(code, "authorization_pending") || !strcmp(code, "slow_down")) {
        if (!strcmp(code, "slow_down")) state.interval = state.interval + 5 <= 60 ? state.interval + 5 : 60;
        state.next = now + state.interval;
        google_state_write(state_fd, &state);
        close(state_fd);
        secure_zero(&state, sizeof(state));
        free(reply);
        google_reply(fd, "pending", NULL);
        return;
    }
    if (!strcmp(code, "access_denied")) snprintf(error, sizeof(error), "%s", T(S_GOOGLE_DENIED));
    else if (!strcmp(code, "expired_token")) snprintf(error, sizeof(error), "%s", T(S_GOOGLE_EXPIRED));
    else google_refusal(reply, status, error, sizeof(error));
    free(reply);
    google_state_finish(state_fd);
    secure_zero(&state, sizeof(state));
    log_message("Google Drive sign-in from %s ended: %s", peer, error);
    google_reply(fd, "failed", error);
}

/* POST /upload-google-cancel: forget the code; the user can start again. */
static void google_sign_in_cancel(int fd)
{
    const int state_fd = google_state_open(false);
    if (state_fd >= 0) google_state_finish(state_fd);
    google_reply(fd, "none", NULL);
}
