#pragma once
// Signing in to Google Drive and Dropbox on the Cloud Upload tab, included by APC_Upload.h. The camera keeps what the
// service gives it in the credentials file, in the section and form the uploader already reads (client_id, for Google
// client_secret, and a token holding a refresh_token). Neither needs the user to make an app of their own: the camera
// signs in as ArduPilot's app (include/apcam/cloud_clients.h).
//
// Google uses its sign-in for devices without a keyboard (OAuth 2.0 device authorization, RFC 8628): the page shows a
// code, and the camera polls Google until the user has entered it elsewhere. Dropbox uses an authorization code the
// user copies back (OAuth 2.0 with PKCE, RFC 7636). The device code or the verifier stays on the camera in a file
// beside the credentials, which also carries the sign-in from one request (process) to the next; a lock on it keeps
// two pages from using it at once.
#include "../include/apcam/cloud_clients.h"
#include "../include/apcam/sha256.h"
#include "../camera_app/include/camera_app/https.h"
#include "../camera_app/src/upload/upload_util.h"
#if APCAM_UPLOAD_EMBED_CA
#include "build/upload_ca_bundle.h" /* upload_embedded_ca, made by tools/embed_ca.py */
#endif

#include <sys/file.h>

#define SIGN_IN_REPLY_BYTES 8192
#define TOKEN_CHARS "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/+="

/* ---- shared ---- */

/* One form POST to a service's sign-in server. The reply's body is in `body`, NUL-terminated. False with a message
 * in `error` (from the `unreachable` format) if the service could not be asked or did not answer. */
static bool sign_in_post(const char *service_host, const char *path, const char *form, char *body, size_t body_size,
                         int *status, string_id unreachable, char *error, size_t error_size)
{
    if (!ca_https_clock_plausible()) {
        snprintf(error, error_size, "%s", T(S_SIGN_IN_CLOCK));
        return false;
    }
    char host[128];
    snprintf(host, sizeof(host), "%s", service_host);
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
     * CAMERA_APP_UPLOAD_TEST_NAME as the name its certificate carries) stands in for the service. */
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
        if (ok && response.truncated) {
            /* Fields near the start of a reply that did not fit could be used, so it is not used at all. */
            snprintf(reason, sizeof(reason), "reply too long");
            ok = false;
        }
        ca_https_close(connection);
        *status = response.status;
    }
    if (!ok) snprintf(error, error_size, T(unreachable), reason);
    return ok;
}

/* Appends "&name=value" (no "&" first), percent-encoded. */
static bool sign_in_form_add(char *form, size_t size, size_t *used, const char *name, const char *value)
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

/* The service's reason for a refusal, for the page: "invalid_client: The OAuth client was not found." */
static void sign_in_refusal(const char *body, int status, string_id failed, char *error, size_t error_size)
{
    char code[48] = "", description[128] = "", reason[200];
    json_string(body, "error", code, sizeof(code));
    json_string(body, "error_description", description, sizeof(description));
    if (code[0]) snprintf(reason, sizeof(reason), "%s%s%s", code, description[0] ? ": " : "", description);
    else snprintf(reason, sizeof(reason), "HTTP %d", status);
    snprintf(error, error_size, T(failed), reason);
}

/* Only characters that are safe anywhere on the page or in the credentials file. */
static bool sign_in_plain(const char *text, const char *allowed)
{
    return text[0] != '\0' && strspn(text, allowed) == strlen(text);
}

static void sign_in_json_text(APC_StringBuffer *out, const char *text)
{
    out->append("\"");
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') out->appendf("\\%c", *p);
        else if (*p < 0x20 || *p == '<' || *p == '>' || *p == '&') out->appendf("\\u%04x", *p);
        else out->append_n((const char *)p, 1);
    }
    out->append("\"");
}

static void sign_in_reply(int fd, const char *state, const char *message, const APC_StringBuffer *extra = NULL)
{
    APC_StringBuffer body;
    body.append("{\"state\":");
    sign_in_json_text(&body, state);
    if (message != NULL && message[0]) {
        body.append(",\"message\":");
        sign_in_json_text(&body, message);
    }
    if (extra != NULL) body.append_n(extra->data(), extra->size());
    body.append("}\n");
    send_response(fd, 200, "OK", "application/json; charset=utf-8", body.data(), body.size(), "Cache-Control: no-store\r\n");
}

static uint64_t sign_in_now_s(void)
{
    return monotonic_ms() / 1000U; /* the same clock in every request's process */
}

/* The file holding a sign-in in progress, beside the credentials: rclone.conf.<service>-signin. */
static void sign_in_state_path(const char *service, char *path, size_t size)
{
    snprintf(path, size, "%s.%s-signin", upload_rclone_config_path(), service);
}

/* Opens and locks the state file; -1 if there is none (and `create` is false) or it cannot be locked. */
static int sign_in_state_open(const char *service, bool create)
{
    char path[PATH_MAX];
    sign_in_state_path(service, path, sizeof(path));
    for (int tries = 0; tries < 4; tries++) {
        const int fd = open(path, O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0), 0600);
        if (fd < 0) return -1;
        if (flock(fd, LOCK_EX) != 0) {
            close(fd);
            return -1;
        }
        /* Whoever held the lock before us may have removed the file, and another sign-in made a new one: what is
         * locked must be the file the path names now, or this request would remove that sign-in. */
        struct stat held, named;
        if (fstat(fd, &held) == 0 && stat(path, &named) == 0 && held.st_dev == named.st_dev && held.st_ino == named.st_ino) {
            (void)fchmod(fd, 0600); /* a file left with other permissions is not kept that way */
            return fd;
        }
        close(fd);
    }
    return -1;
}

/* Ends the sign-in: the file is removed while still locked, so a waiting request finds it gone. */
static void sign_in_state_finish(const char *service, int fd)
{
    char path[PATH_MAX];
    sign_in_state_path(service, path, sizeof(path));
    (void)unlink(path);
    close(fd);
}

/* The state file's text, NUL-terminated, or false. */
static bool sign_in_state_text(int fd, char *text, size_t size)
{
    const ssize_t length = pread(fd, text, size - 1, 0);
    if (length <= 0) return false;
    text[length] = '\0';
    return true;
}

static bool sign_in_state_store(int fd, const char *text)
{
    const size_t length = strlen(text);
    return ftruncate(fd, 0) == 0 && pwrite(fd, text, length, 0) == (ssize_t)length && fsync(fd) == 0;
}

/* The value after "\n<key>=" (or "<key>=" at the start), up to the end of its line. */
static bool sign_in_state_value(const char *text, const char *key, char *out, size_t size)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "%s=", key);
    const char *p = text;
    while (p != NULL && strncmp(p, pattern, strlen(pattern)) != 0) {
        p = strchr(p, '\n');
        if (p != NULL) p++;
    }
    if (p == NULL) return false;
    p += strlen(pattern);
    const size_t length = strcspn(p, "\n");
    if (length == 0 || length >= size) return false;
    memcpy(out, p, length);
    out[length] = '\0';
    return true;
}

/* Each sign-in has an attempt number, which the start reply gives to the page and the page sends back with every later
 * request. A page that was left open (another tab, an old tab) is then not mistaken for the current sign-in. */
#define SIGN_IN_ATTEMPT_CHARS 32

static bool sign_in_attempt_new(char out[SIGN_IN_ATTEMPT_CHARS + 1])
{
    unsigned char random_bytes[SIGN_IN_ATTEMPT_CHARS / 2];
    const int random_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    const bool ok = random_fd >= 0 && read(random_fd, random_bytes, sizeof(random_bytes)) == (ssize_t)sizeof(random_bytes);
    if (random_fd >= 0) close(random_fd);
    if (!ok) return false;
    for (size_t i = 0; i < sizeof(random_bytes); i++) snprintf(out + 2 * i, 3, "%02x", random_bytes[i]);
    return true;
}

/* Whether the request carries the attempt number the state file holds. */
static bool sign_in_attempt_current(const char *state_text, const APC_HTTPRequest *request)
{
    char stored[SIGN_IN_ATTEMPT_CHARS + 8];
    size_t length = 0;
    char *given = form_value(request, "attempt", &length);
    bool same = given != NULL && sign_in_state_value(state_text, "attempt", stored, sizeof(stored)) && length == strlen(stored);
    if (same) {
        unsigned char difference = 0;
        for (size_t i = 0; i < length; i++) difference |= (unsigned char)(given[i] ^ stored[i]);
        same = difference == 0;
    }
    free(given);
    return same;
}

/* The same check for a request that holds the state file's lock already. */
static bool sign_in_attempt_current_state(int state_fd, const APC_HTTPRequest *request)
{
    char text[1024];
    const bool ok = sign_in_state_text(state_fd, text, sizeof(text)) && sign_in_attempt_current(text, request);
    secure_zero(text, sizeof(text));
    return ok;
}

/* Cancel from the page: only the sign-in the page started is forgotten, not one started since in another tab. */
static void sign_in_cancel(int fd, const APC_HTTPRequest *request, const char *service)
{
    const int state_fd = sign_in_state_open(service, false);
    if (state_fd >= 0) {
        char text[1024];
        if (sign_in_state_text(state_fd, text, sizeof(text)) && sign_in_attempt_current(text, request)) sign_in_state_finish(service, state_fd);
        else close(state_fd);
        secure_zero(text, sizeof(text));
    }
    sign_in_reply(fd, "none", NULL);
}

/* Signing out ends any sign-in still waiting, so a page left open cannot sign the camera in again. */
static void sign_in_forget(const char *service)
{
    const int state_fd = sign_in_state_open(service, false);
    if (state_fd >= 0) sign_in_state_finish(service, state_fd);
}

/* The token the service gave, in rclone's form: {"access_token":...,"token_type":...,"refresh_token":...,"expiry":...}.
 * False if it holds anything that could break the credentials file's lines. */
static bool sign_in_token(const char *reply, const char *type, char *out, size_t size)
{
    char access[2560], refresh[512];
    double expires_in = 3600;
    bool ok = json_string(reply, "access_token", access, sizeof(access)) &&
              json_string(reply, "refresh_token", refresh, sizeof(refresh)) &&
              sign_in_plain(access, TOKEN_CHARS) && sign_in_plain(refresh, TOKEN_CHARS);
    json_number(reply, "expires_in", &expires_in);
    if (ok) {
        const time_t expiry = time(NULL) + (expires_in > 0 && expires_in < 86400 ? (time_t)expires_in : 3600);
        struct tm utc;
        char when[32] = "";
        if (gmtime_r(&expiry, &utc) != NULL) strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &utc);
        const int length = snprintf(out, size, "{\"access_token\":\"%s\",\"token_type\":\"%s\",\"refresh_token\":\"%s\",\"expiry\":\"%s\"}",
                                    access, type, refresh, when);
        ok = length > 0 && length < (int)size;
    }
    secure_zero(access, sizeof(access));
    secure_zero(refresh, sizeof(refresh));
    return ok;
}

/* Saves a section to the credentials file; on failure `error` says why. The caller holds the sign-in's state lock until
 * this has returned, so a cancel or a sign out cannot slip in between the service's answer and the save. */
static bool sign_in_save(const char *peer, const char *service_name, const char *remote, const char *section,
                         char *error, size_t error_size)
{
    const bool saved = upload_replace_section(upload_rclone_config_path(), remote, section, error, error_size);
    if (saved) log_message("signed in to %s from %s", service_name, peer);
    else log_message("%s sign-in from %s not saved: %s", service_name, peer, error);
    return saved;
}

/* ---- Google Drive ---- */

#define GOOGLE_DEVICE_GRANT "urn:ietf:params:oauth:grant-type:device_code"

static bool google_sign_in_available(void)
{
    return APCAM_GOOGLE_CLIENT_ID[0] != '\0' && APCAM_GOOGLE_CLIENT_SECRET[0] != '\0';
}

/* The Google sign-in in progress: its device code, how often Google may be asked, and until when. */
struct google_sign_in_state {
    char attempt[SIGN_IN_ATTEMPT_CHARS + 1];
    char device_code[512];
    unsigned interval;
    uint64_t expires, next; /* sign_in_now_s() */
};

static bool google_state_read(int fd, google_sign_in_state *state)
{
    char text[1024], number[24];
    bool ok = sign_in_state_text(fd, text, sizeof(text)) &&
              sign_in_state_value(text, "attempt", state->attempt, sizeof(state->attempt)) &&
              sign_in_state_value(text, "device_code", state->device_code, sizeof(state->device_code));
    ok = ok && sign_in_state_value(text, "interval", number, sizeof(number)) && (state->interval = (unsigned)atoi(number)) > 0;
    ok = ok && sign_in_state_value(text, "expires", number, sizeof(number)) && (state->expires = strtoull(number, NULL, 10)) > 0;
    ok = ok && sign_in_state_value(text, "next", number, sizeof(number));
    if (ok) state->next = strtoull(number, NULL, 10);
    secure_zero(text, sizeof(text));
    return ok;
}

static bool google_state_write(int fd, const google_sign_in_state *state)
{
    char text[1024];
    const int length = snprintf(text, sizeof(text), "attempt=%s\ninterval=%u\nexpires=%llu\nnext=%llu\ndevice_code=%s\n",
                                state->attempt, state->interval, (unsigned long long)state->expires,
                                (unsigned long long)state->next, state->device_code);
    const bool ok = length > 0 && length < (int)sizeof(text) && sign_in_state_store(fd, text);
    secure_zero(text, sizeof(text));
    return ok;
}

/* POST /upload-google-start: a new code for the user to enter. Any sign-in already waiting is replaced. */
static void google_sign_in_start(int fd)
{
    char error[320];
    if (!google_sign_in_available()) {
        sign_in_reply(fd, "failed", T(S_GOOGLE_UNAVAILABLE));
        return;
    }
    char form[512];
    size_t used = 0;
    form[0] = '\0';
    if (!sign_in_form_add(form, sizeof(form), &used, "client_id", APCAM_GOOGLE_CLIENT_ID) ||
        !sign_in_form_add(form, sizeof(form), &used, "scope", APCAM_GOOGLE_DRIVE_SCOPE)) {
        snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "request too long");
        sign_in_reply(fd, "failed", error);
        return;
    }
    char *reply = (char *)calloc(1, SIGN_IN_REPLY_BYTES);
    int status = 0;
    if (reply == NULL) {
        sign_in_reply(fd, "failed", T(S_OUT_OF_MEMORY));
        return;
    }
    if (!sign_in_post(APCAM_GOOGLE_AUTH_HOST, "/device/code", form, reply, SIGN_IN_REPLY_BYTES, &status,
                      S_GOOGLE_UNREACHABLE, error, sizeof(error))) {
        log_message("Google sign-in could not start: %s", error);
        sign_in_reply(fd, "failed", error);
        free(reply);
        return;
    }
    google_sign_in_state state;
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
        sign_in_refusal(reply, status, S_GOOGLE_FAILED, error, sizeof(error));
        log_message("Google sign-in could not start: %s", error);
        sign_in_reply(fd, "failed", error);
        free(reply);
        return;
    }
    free(reply);
    if (!sign_in_plain(state.device_code, TOKEN_CHARS) ||
        !sign_in_plain(user_code, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789- ") ||
        strncmp(url, "https://", 8) != 0 ||
        !sign_in_plain(url, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~/:?=%")) {
        snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "unexpected reply");
        sign_in_reply(fd, "failed", error);
        return;
    }
    if (!sign_in_attempt_new(state.attempt)) {
        snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "no random numbers");
        sign_in_reply(fd, "failed", error);
        return;
    }
    state.interval = interval >= 1 && interval <= 60 ? (unsigned)interval : 5U;
    const uint64_t now = sign_in_now_s();
    state.expires = now + (expires_in >= 60 && expires_in <= 3600 ? (uint64_t)expires_in : 1800U);
    state.next = now + state.interval;
    const int state_fd = sign_in_state_open("google", true);
    if (state_fd < 0 || !google_state_write(state_fd, &state)) {
        snprintf(error, sizeof(error), T(S_UPLOAD_CRED_FAILED), strerror(errno));
        if (state_fd >= 0) sign_in_state_finish("google", state_fd);
        secure_zero(&state, sizeof(state));
        sign_in_reply(fd, "failed", error);
        return;
    }
    close(state_fd);
    APC_StringBuffer extra;
    extra.append(",\"code\":");
    sign_in_json_text(&extra, user_code);
    extra.append(",\"url\":");
    sign_in_json_text(&extra, url);
    extra.appendf(",\"interval\":%u,\"attempt\":\"%s\"", state.interval, state.attempt);
    secure_zero(&state, sizeof(state));
    sign_in_reply(fd, "code", NULL, &extra);
}

/* POST /upload-google-poll: has the user allowed access yet? Google is asked no more often than it said. */
static void google_sign_in_poll(int fd, const APC_HTTPRequest *request, const char *peer)
{
    char error[320];
    const int state_fd = sign_in_state_open("google", false);
    google_sign_in_state state;
    if (state_fd < 0 || !google_state_read(state_fd, &state)) {
        if (state_fd >= 0) sign_in_state_finish("google", state_fd);
        sign_in_reply(fd, "failed", T(S_SIGN_IN_SUPERSEDED));  /* the sign-in is gone: cancelled, or replaced elsewhere */
        return;
    }
    if (!sign_in_attempt_current_state(state_fd, request)) {
        /* A newer sign-in was started (another tab): it is left alone, and this page is told. */
        close(state_fd);
        secure_zero(&state, sizeof(state));
        sign_in_reply(fd, "failed", T(S_SIGN_IN_SUPERSEDED));
        return;
    }
    const uint64_t now = sign_in_now_s();
    if (now >= state.expires) {
        sign_in_state_finish("google", state_fd);
        secure_zero(&state, sizeof(state));
        sign_in_reply(fd, "failed", T(S_GOOGLE_EXPIRED));
        return;
    }
    if (now < state.next) {
        close(state_fd);
        secure_zero(&state, sizeof(state));
        sign_in_reply(fd, "pending", NULL);
        return;
    }
    char form[1024];
    size_t used = 0;
    form[0] = '\0';
    const bool formed = sign_in_form_add(form, sizeof(form), &used, "client_id", APCAM_GOOGLE_CLIENT_ID) &&
                        sign_in_form_add(form, sizeof(form), &used, "client_secret", APCAM_GOOGLE_CLIENT_SECRET) &&
                        sign_in_form_add(form, sizeof(form), &used, "device_code", state.device_code) &&
                        sign_in_form_add(form, sizeof(form), &used, "grant_type", GOOGLE_DEVICE_GRANT);
    if (!formed) {
        secure_zero(form, sizeof(form));
        sign_in_state_finish("google", state_fd);
        secure_zero(&state, sizeof(state));
        snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "request too long");
        sign_in_reply(fd, "failed", error);
        return;
    }
    char *reply = (char *)calloc(1, SIGN_IN_REPLY_BYTES);
    int status = 0;
    const bool asked = reply != NULL && sign_in_post(APCAM_GOOGLE_AUTH_HOST, "/token", form, reply, SIGN_IN_REPLY_BYTES,
                                                     &status, S_GOOGLE_UNREACHABLE, error, sizeof(error));
    secure_zero(form, sizeof(form));
    /* The next question is timed from when this one ended: a request that timed out took 15 s of the interval. */
    const uint64_t after = sign_in_now_s();
    if (!asked) {
        /* Not answered (no internet just now, say): keep waiting, and say why on the page. */
        state.next = after + state.interval;
        const bool kept = google_state_write(state_fd, &state);
        if (kept) close(state_fd);
        else sign_in_state_finish("google", state_fd); /* the pace cannot be kept: stop rather than ask too often */
        secure_zero(&state, sizeof(state));
        if (!kept) snprintf(error, sizeof(error), T(S_UPLOAD_CRED_FAILED), strerror(errno));
        sign_in_reply(fd, kept ? "pending" : "failed", kept ? (reply != NULL ? error : T(S_OUT_OF_MEMORY)) : error);
        free(reply);
        return;
    }
    char code[48] = "";
    json_string(reply, "error", code, sizeof(code));
    if (status == 200) {
        char token[3500], section[4096];
        const bool made = sign_in_token(reply, "Bearer", token, sizeof(token)) &&
                          snprintf(section, sizeof(section), "[%s]\ntype = drive\nclient_id = %s\nclient_secret = %s\n"
                                   "scope = drive.file\ntoken = %s\n\n", UPLOAD_REMOTE_NAME, APCAM_GOOGLE_CLIENT_ID,
                                   APCAM_GOOGLE_CLIENT_SECRET, token) < (int)sizeof(section);
        secure_zero(reply, SIGN_IN_REPLY_BYTES);
        secure_zero(token, sizeof(token));
        free(reply);
        bool saved = false;
        if (!made) snprintf(error, sizeof(error), T(S_GOOGLE_FAILED), "unexpected reply");
        else saved = sign_in_save(peer, "Google Drive", UPLOAD_REMOTE_NAME, section, error, sizeof(error));
        sign_in_state_finish("google", state_fd); /* only now: a cancel waits for the save, and finds the sign-in gone */
        secure_zero(&state, sizeof(state));
        secure_zero(section, sizeof(section));
        sign_in_reply(fd, saved ? "done" : "failed", saved ? T(S_GOOGLE_DONE) : error);
        return;
    }
    if (!strcmp(code, "authorization_pending") || !strcmp(code, "slow_down")) {
        if (!strcmp(code, "slow_down")) state.interval = state.interval + 5 <= 60 ? state.interval + 5 : 60;
        state.next = after + state.interval;
        const bool kept = google_state_write(state_fd, &state);
        if (kept) close(state_fd);
        else sign_in_state_finish("google", state_fd);
        secure_zero(&state, sizeof(state));
        free(reply);
        if (!kept) snprintf(error, sizeof(error), T(S_UPLOAD_CRED_FAILED), strerror(errno));
        sign_in_reply(fd, kept ? "pending" : "failed", kept ? NULL : error);
        return;
    }
    if (!strcmp(code, "access_denied")) snprintf(error, sizeof(error), "%s", T(S_GOOGLE_DENIED));
    else if (!strcmp(code, "expired_token")) snprintf(error, sizeof(error), "%s", T(S_GOOGLE_EXPIRED));
    else sign_in_refusal(reply, status, S_GOOGLE_FAILED, error, sizeof(error));
    free(reply);
    sign_in_state_finish("google", state_fd);
    secure_zero(&state, sizeof(state));
    log_message("Google Drive sign-in from %s ended: %s", peer, error);
    sign_in_reply(fd, "failed", error);
}

/* ---- Dropbox ---- */

#define DROPBOX_SIGN_IN_SECONDS 1800U /* a sign-in left longer than this is forgotten */

static bool dropbox_sign_in_available(void)
{
    return APCAM_DROPBOX_APP_KEY[0] != '\0';
}

/* Base64url without padding (RFC 4648 section 5), as PKCE uses. */
static void sign_in_base64url(const unsigned char *data, size_t length, char *out)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0;
    for (size_t i = 0; i < length; i += 3) {
        const unsigned value = (unsigned)data[i] << 16 | (i + 1 < length ? (unsigned)data[i + 1] << 8 : 0U) |
                               (i + 2 < length ? (unsigned)data[i + 2] : 0U);
        out[o++] = alphabet[(value >> 18) & 63];
        out[o++] = alphabet[(value >> 12) & 63];
        if (i + 1 < length) out[o++] = alphabet[(value >> 6) & 63];
        if (i + 2 < length) out[o++] = alphabet[value & 63];
    }
    out[o] = '\0';
}

/* The PKCE challenge for a verifier: base64url(SHA-256(verifier)). */
static void dropbox_challenge(const char *verifier, char out[44])
{
    apcam::SHA256 hash;
    hash.update(verifier, strlen(verifier));
    const std::string hex = hash.finish();
    unsigned char digest[32];
    for (unsigned i = 0; i < 32; i++) digest[i] = (unsigned char)strtoul(hex.substr(2 * i, 2).c_str(), NULL, 16);
    sign_in_base64url(digest, sizeof(digest), out);
}

/* POST /upload-dropbox-start: a new verifier, and the address of Dropbox's page for the user to open. */
static void dropbox_sign_in_start(int fd)
{
    char error[320];
    if (!dropbox_sign_in_available()) {
        sign_in_reply(fd, "failed", T(S_DROPBOX_UNAVAILABLE));
        return;
    }
    /* 32 random bytes make a 43-character verifier, the shortest PKCE allows. */
    unsigned char random_bytes[32];
    char verifier[48], challenge[44];
    const int random_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    const bool random_ok = random_fd >= 0 && read(random_fd, random_bytes, sizeof(random_bytes)) == (ssize_t)sizeof(random_bytes);
    if (random_fd >= 0) close(random_fd);
    if (!random_ok) {
        snprintf(error, sizeof(error), T(S_DROPBOX_FAILED), "no random numbers");
        sign_in_reply(fd, "failed", error);
        return;
    }
    sign_in_base64url(random_bytes, sizeof(random_bytes), verifier);
    secure_zero(random_bytes, sizeof(random_bytes));
    dropbox_challenge(verifier, challenge);
    char attempt[SIGN_IN_ATTEMPT_CHARS + 1];
    if (!sign_in_attempt_new(attempt)) {
        secure_zero(verifier, sizeof(verifier));
        snprintf(error, sizeof(error), T(S_DROPBOX_FAILED), "no random numbers");
        sign_in_reply(fd, "failed", error);
        return;
    }
    char text[192];
    snprintf(text, sizeof(text), "attempt=%s\nexpires=%llu\nverifier=%s\n", attempt,
             (unsigned long long)(sign_in_now_s() + DROPBOX_SIGN_IN_SECONDS), verifier);
    secure_zero(verifier, sizeof(verifier));
    const int state_fd = sign_in_state_open("dropbox", true);
    const bool stored = state_fd >= 0 && sign_in_state_store(state_fd, text);
    secure_zero(text, sizeof(text));
    if (!stored) {
        snprintf(error, sizeof(error), T(S_UPLOAD_CRED_FAILED), strerror(errno));
        if (state_fd >= 0) sign_in_state_finish("dropbox", state_fd);
        sign_in_reply(fd, "failed", error);
        return;
    }
    close(state_fd);
    /* With no redirect_uri, Dropbox shows the user a code to copy. offline: a refresh token as well. */
    char url[512];
    size_t used = (size_t)snprintf(url, sizeof(url), "%s?", APCAM_DROPBOX_AUTHORIZE_URL);
    url[used] = '\0';
    char query[400];
    size_t query_used = 0;
    query[0] = '\0';
    const bool formed = sign_in_form_add(query, sizeof(query), &query_used, "client_id", APCAM_DROPBOX_APP_KEY) &&
                        sign_in_form_add(query, sizeof(query), &query_used, "response_type", "code") &&
                        sign_in_form_add(query, sizeof(query), &query_used, "token_access_type", "offline") &&
                        sign_in_form_add(query, sizeof(query), &query_used, "scope", APCAM_DROPBOX_SCOPES) &&
                        sign_in_form_add(query, sizeof(query), &query_used, "code_challenge", challenge) &&
                        sign_in_form_add(query, sizeof(query), &query_used, "code_challenge_method", "S256") &&
                        used + query_used < sizeof(url);
    if (!formed) {
        const int state_fd2 = sign_in_state_open("dropbox", false);
        if (state_fd2 >= 0) sign_in_state_finish("dropbox", state_fd2);
        snprintf(error, sizeof(error), T(S_DROPBOX_FAILED), "link too long");
        sign_in_reply(fd, "failed", error);
        return;
    }
    snprintf(url + used, sizeof(url) - used, "%s", query);
    APC_StringBuffer extra;
    extra.append(",\"url\":");
    sign_in_json_text(&extra, url);
    extra.appendf(",\"attempt\":\"%s\"", attempt);
    sign_in_reply(fd, "link", NULL, &extra);
}

/* POST /upload-dropbox-finish with the code Dropbox showed: exchanged, with the verifier, for the token. */
static void dropbox_sign_in_finish(int fd, const APC_HTTPRequest *request, const char *peer)
{
    char error[320];
    size_t code_length = 0;
    char *code = form_value(request, "code", &code_length);
    if (code != NULL) upload_trim(code, &code_length);
    if (code == NULL || code_length == 0 || code_length > 256 || !sign_in_plain(code, TOKEN_CHARS)) {
        free(code);
        sign_in_reply(fd, "retry", T(S_DROPBOX_CODE_INVALID));
        return;
    }
    const int state_fd = sign_in_state_open("dropbox", false);
    char text[256], verifier[64], expires[24];
    const bool found = state_fd >= 0 && sign_in_state_text(state_fd, text, sizeof(text)) &&
                       sign_in_state_value(text, "verifier", verifier, sizeof(verifier)) &&
                       sign_in_state_value(text, "expires", expires, sizeof(expires)) &&
                       sign_in_now_s() < strtoull(expires, NULL, 10);
    const bool current = found && sign_in_attempt_current(text, request);
    secure_zero(text, sizeof(text));
    if (found && !current) {
        /* The code is for a sign-in that a newer one (another tab) has replaced; the newer one is left alone. */
        close(state_fd);
        secure_zero(code, code_length);
        free(code);
        secure_zero(verifier, sizeof(verifier));
        sign_in_reply(fd, "failed", T(S_SIGN_IN_SUPERSEDED));
        return;
    }
    if (!found) {
        if (state_fd >= 0) sign_in_state_finish("dropbox", state_fd);
        secure_zero(code, code_length);
        free(code);
        secure_zero(verifier, sizeof(verifier));
        sign_in_reply(fd, "failed", T(S_DROPBOX_NO_SIGN_IN));
        return;
    }
    /* A code of 256 characters, each percent-encoded, is 768; the rest is under 150. */
    char form[1024];
    size_t used = 0;
    form[0] = '\0';
    const bool formed = sign_in_form_add(form, sizeof(form), &used, "code", code) &&
                        sign_in_form_add(form, sizeof(form), &used, "grant_type", "authorization_code") &&
                        sign_in_form_add(form, sizeof(form), &used, "code_verifier", verifier) &&
                        sign_in_form_add(form, sizeof(form), &used, "client_id", APCAM_DROPBOX_APP_KEY);
    secure_zero(code, code_length);
    free(code);
    if (!formed) {
        secure_zero(form, sizeof(form));
        close(state_fd);
        secure_zero(verifier, sizeof(verifier));
        sign_in_reply(fd, "retry", T(S_DROPBOX_CODE_INVALID));
        return;
    }
    char *reply = (char *)calloc(1, SIGN_IN_REPLY_BYTES);
    int status = 0;
    const bool asked = reply != NULL && sign_in_post(APCAM_DROPBOX_API_HOST, "/oauth2/token", form, reply, SIGN_IN_REPLY_BYTES,
                                                     &status, S_DROPBOX_UNREACHABLE, error, sizeof(error));
    secure_zero(form, sizeof(form));
    if (!asked) {
        /* Not answered: the user can press Finish again with the same code. */
        close(state_fd);
        secure_zero(verifier, sizeof(verifier));
        sign_in_reply(fd, "retry", reply != NULL ? error : T(S_OUT_OF_MEMORY));
        free(reply);
        return;
    }
    if (status == 200) {
        char token[3500], section[4096];
        const bool made = sign_in_token(reply, "bearer", token, sizeof(token)) &&
                          snprintf(section, sizeof(section), "[%s]\ntype = dropbox\nclient_id = %s\ntoken = %s\n\n",
                                   APCAM_UPLOAD_DROPBOX_NAME, APCAM_DROPBOX_APP_KEY, token) < (int)sizeof(section);
        secure_zero(reply, SIGN_IN_REPLY_BYTES);
        secure_zero(token, sizeof(token));
        free(reply);
        bool saved = false;
        if (!made) snprintf(error, sizeof(error), T(S_DROPBOX_FAILED), "unexpected reply");
        else saved = sign_in_save(peer, "Dropbox", APCAM_UPLOAD_DROPBOX_NAME, section, error, sizeof(error));
        sign_in_state_finish("dropbox", state_fd); /* only now: a cancel waits for the save, and finds the sign-in gone */
        secure_zero(verifier, sizeof(verifier));
        secure_zero(section, sizeof(section));
        sign_in_reply(fd, saved ? "done" : "failed", saved ? T(S_DROPBOX_DONE) : error);
        return;
    }
    char reason[48] = "";
    json_string(reply, "error", reason, sizeof(reason));
    if (!strcmp(reason, "invalid_grant")) {
        /* A mistyped code, or one already used or too old: the verifier is kept, so a correct copy still works. */
        close(state_fd);
        secure_zero(verifier, sizeof(verifier));
        free(reply);
        sign_in_reply(fd, "retry", T(S_DROPBOX_CODE_REFUSED));
        return;
    }
    sign_in_refusal(reply, status, S_DROPBOX_FAILED, error, sizeof(error));
    free(reply);
    sign_in_state_finish("dropbox", state_fd);
    secure_zero(verifier, sizeof(verifier));
    log_message("Dropbox sign-in from %s ended: %s", peer, error);
    sign_in_reply(fd, "failed", error);
}
