// The recovery launcher and shell services are outside the application bundle.
// Publish a fully checked second copy for the next boot. Never overwrite active.
static void handle_c13_upgrade(int fd, const APC_HTTPRequest *request)
{
    constexpr const char *store = "/oem/apcam-update";
    char name[201], type[80];
    if (!valid_csrf_header(request)) {
        send_text_errorf(fd, 403, "Forbidden", S_CSRF_RELOAD); return;
    }
    if (access("/run/apcam-overlay", F_OK)) {
        send_text_error(fd, 409, "Conflict", "Boot the C13 application overlay before uploading an update.", nullptr); return;
    }
    if (!request->content_length || request->content_length > 1024*1024) {
        send_text_errorf(fd, 413, "Payload Too Large", S_E_FW_SIZE); return;
    }
    if (!find_header(request, "Content-Type", type, sizeof(type)) || strcmp(type, "application/octet-stream")) {
        send_text_errorf(fd, 415, "Unsupported Media Type", S_E_FW_CONTENT_TYPE); return;
    }
    if (!find_header(request, "X-Firmware-Name", name, sizeof(name)) || !valid_firmware_name(name)) {
        send_text_errorf(fd, 400, "Bad Request", S_E_FW_NAME, FIRMWARE_NAME_PATTERNS); return;
    }
    APC_FileDescriptor directory(open(store, O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC));
    APC_FileDescriptor lock(open(UPGRADE_LOCK_PATH, O_RDWR|O_CREAT|O_CLOEXEC, 0600));
    if (directory.get() < 0 || lock.get() < 0 || flock(lock.get(), LOCK_EX|LOCK_NB)) {
        send_text_error(fd, 409, "Conflict", "Update storage is unavailable or busy.", nullptr); return;
    }
    if (!access("/run/apcam-trial", F_OK) || !faccessat(directory.get(), "pending.c13", F_OK, 0)) {
        send_text_error(fd, 409, "Conflict", "An application update is already pending.", nullptr); return;
    }
    // A power loss may have left a partial upload. Reclaim it under the lock.
    if (unlinkat(directory.get(), "upload.tmp", 0) && errno != ENOENT) {
        send_text_error(fd, 500, "Update failed", "Could not clear the interrupted upload.", nullptr); return;
    }
    struct statvfs space{};
    if (fstatvfs(directory.get(), &space) ||
        uint64_t(space.f_bavail)*space.f_frsize < request->content_length + 64*1024) {
        send_text_error(fd, 507, "Insufficient Storage", "Insufficient OEM space for the candidate and settings.", nullptr); return;
    }
    // The lock owns this name, including a partial upload left by a power loss.
    const char *path = "/oem/apcam-update/upload.tmp";
    APC_FileDescriptor file(open(path, O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC|O_NOFOLLOW, 0600));
    size_t received = 0;
    if (file.get() < 0 || !receive_upload_body(fd, request, file.get(), &received) ||
        received != request->content_length || fsync(file.get())) {
        unlink(path);
        send_text_error(fd, 500, "Upload failed", "Incomplete application upload.", nullptr); return;
    }
    struct sigaction previous{}, reap{};
    reap.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &reap, &previous);
    pid_t pid = fork();
    if (pid == 0) {
        execl("/oem/apcam-update/c13-overlay", "c13-overlay", "check", path, (char *)nullptr);
        _exit(127);
    }
    int status = 0;
    pid_t result = -1;
    if (pid > 0) do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
    sigaction(SIGCHLD, &previous, nullptr);
    if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) {
        unlink(path);
        send_text_error(fd, 400, "Bad Request", "Invalid C13 HW1.0 application package.", nullptr); return;
    }
    if (renameat(directory.get(), "upload.tmp", directory.get(), "pending.c13") || fsync(directory.get())) {
        unlink(path);
        send_text_error(fd, 500, "Update failed", "Could not durably publish the application.", nullptr); return;
    }
    send_text_error(fd, 201, "Created", "C13 application verified. Reboot to activate it.", nullptr);
}

// The installed boot hook marks a candidate after starting the services. A
// healthy boot promotes it automatically, including on earlier installations.
// A live camera-app that has delivered frames on both streams.
static bool c13_candidate_healthy()
{
    size_t length = 0;
    char *ready = read_file(CAMERA_READY_PATH, 4096, &length);
    const char *line = ready ? strstr(ready, "\npid=") : nullptr;
    const long pid = line ? strtol(line + 5, nullptr, 10) : 0;
    free(ready);
    if (pid <= 1 || kill(pid_t(pid), 0)) return false;
    char *streams = read_file(CAMERA_READY_PATH ".streams", 32, &length);
    const bool healthy = streams && strtol(streams, nullptr, 10) == pid;
    free(streams);
    return healthy;
}

static void activate_ready_c13_update()
{
    if (access("/run/apcam-trial", F_OK) || access("/run/apcam-overlay", F_OK) ||
        !c13_candidate_healthy()) return;
    APC_FileDescriptor lock(open(UPGRADE_LOCK_PATH, O_RDWR|O_CREAT|O_CLOEXEC, 0600));
    if (lock.get() < 0 || flock(lock.get(), LOCK_EX|LOCK_NB)) return;
    APC_FileDescriptor directory(open("/oem/apcam-update", O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC));
    if (directory.get() < 0) return;
    if (renameat(directory.get(), "trial.c13", directory.get(), "active.c13") && errno != ENOENT) return;
    if (!fsync(directory.get()) && !unlink("/run/apcam-trial"))
        log_message("Activated C13 application update");
}
