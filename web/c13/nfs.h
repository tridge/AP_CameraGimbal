// NFSv4 media mount for the optional C13 build. The URL is never passed to a shell.
#include <netdb.h>
#include <sys/mount.h>
#include <sys/prctl.h>

static bool parse_nfs_url(const char *url, char host[160], const char **path)
{
    if (strncmp(url, "nfs://", 6) || strlen(url) >= 160) return false;
    const char *start = url + 6;
    const char *slash = strchr(start, '/');
    if (!slash || slash == start) return false;
    size_t length = slash - start;
    if (strspn(start, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != length ||
        !isalnum((unsigned char)start[0]) || !isalnum((unsigned char)slash[-1])) return false;
    for (const char *p = slash; *p; ++p)
        if (!isalnum((unsigned char)*p) && !strchr("/._-", *p)) return false;
    memcpy(host, start, length);
    host[length] = 0;
    *path = slash;
    return true;
}

static bool is_mounted(const char *mountpoint);

static bool mount_nfs_media(const char *host, const char *path, const char *staging)
{
    addrinfo hints{}, *addresses = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, nullptr, &hints, &addresses)) return false;
    bool mounted = false;
    for (auto *a = addresses; a && !mounted; a = a->ai_next) {
        char ip[INET_ADDRSTRLEN], source[192], options[96];
        auto *address = reinterpret_cast<sockaddr_in *>(a->ai_addr);
        if (!inet_ntop(AF_INET, &address->sin_addr, ip, sizeof(ip))) continue;
        snprintf(source, sizeof(source), "%s:%s", ip, path);
        // soft: a lost server fails recording I/O instead of stalling camera control.
        snprintf(options, sizeof(options), "vers=4,minorversion=0,proto=tcp,port=2049,soft,timeo=10,retrans=2,addr=%s", ip);
        mounted = mount(source, staging, "nfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, options) == 0;
    }
    freeaddrinfo(addresses);
    if (!mounted) return false;

    // NFSv4 can accept a mount while OPENs still wait for server recovery.
    // Keep that wait in this worker until the recorder can create a file.
    char probe[128];
    snprintf(probe, sizeof(probe), "%s/.apcam-write-XXXXXX", staging);
    int fd = mkstemp(probe);
    bool writable = false;
    if (fd >= 0) {
        const bool wrote = write(fd, "1", 1) == 1 && fsync(fd) == 0;
        const bool closed = close(fd) == 0;
        writable = unlink(probe) == 0 && wrote && closed;
    }
    if (writable && !is_mounted(C13_NFS_ROOT)) {
        if (!mount(staging, C13_NFS_ROOT, nullptr, MS_MOVE, nullptr)) return true;
        log_message("Cannot activate NFS media mount: %s", strerror(errno));
    }
    umount2(staging, MNT_DETACH);
    return false;
}

// The camera app and Files page follow the same per-boot link. The SD remains
// mounted at its OEM path even when the operator selects a network export.
static void start_nfs_media()
{
    size_t length;
    char *config = read_file(REPLACEMENT_CONFIG_PATH, MAX_CONFIG, &length);
    char url[160]{}, host[160];
    const char *path;
    bool too_long = false;
    if (config) {
        ini_get_value(config, "network", "nfs_url", url, sizeof(url), &too_long);
        free(config);
    } else if (errno != ENOENT) {
        // Do not fall back to the card when the configured medium is unknown.
        log_message("Cannot read media configuration: %s", strerror(errno));
        return;
    }
    if (!too_long && !url[0]) {
        select_c13_media(C13_SD_ROOT);
        return;
    }
    if (too_long || !parse_nfs_url(url, host, &path)) {
        log_message("Invalid NFS media URL");
        return;
    }
    if (mkdir(C13_NFS_ROOT, 0700) && errno != EEXIST) return;
    if (!select_c13_media(C13_NFS_ROOT) || is_mounted(C13_NFS_ROOT)) return;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) { log_message("Cannot start NFS media mount: %s", strerror(errno)); return; }
    if (child) return;
    signal(SIGTERM, SIG_DFL);
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent) _exit(1);
    APC_FileDescriptor lock(open("/run/c13-nfs.lock", O_RDWR|O_CREAT|O_CLOEXEC, 0600));
    if (lock.get() < 0 || flock(lock.get(), LOCK_EX|LOCK_NB)) _exit(1);
    const char *staging = "/run/c13-nfs-staging";
    if (mkdir(staging, 0700) && errno != EEXIST) _exit(1);
    if (is_mounted(staging) && umount2(staging, MNT_DETACH)) _exit(1);
    while (!is_mounted(C13_NFS_ROOT) && !mount_nfs_media(host, path, staging)) {
        log_message("NFS media %s unavailable; retrying in 30 seconds", url);
        sleep(30);
    }
    rmdir(staging);
    _exit(0);
}
