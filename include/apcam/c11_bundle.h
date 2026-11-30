#pragma once

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>

namespace c11 {
constexpr char recovery_tag[] = "APCAM-C11-APP3\n";
constexpr char release_tag[] = "APCAM-C11-ZIP3\n";
constexpr char member[] = "c11-application.bin";
constexpr off_t max_bundle = 20 * 1024 * 1024;

inline bool read_at(int fd, off_t at, void *out, size_t size)
{
    auto *p = static_cast<uint8_t *>(out);
    while (size) {
        ssize_t n = pread(fd, p, size, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        p += n;
        size -= n;
    }
    return true;
}

// Each record ends in the lowercase MD5 of the preceding bytes; verify that
// region via BusyBox md5sum over a socketpair, optionally copying it out.
constexpr unsigned digest_size = 32;
inline bool checked_region(int fd, off_t start, off_t size,
                           FILE *copy = nullptr, size_t skip = 0)
{
    char expected[digest_size];
    if (size <= off_t(digest_size + skip) ||
        !read_at(fd, start + size - digest_size, expected, sizeof(expected))) return false;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets)) return false;
    pid_t pid = fork();
    if (pid == 0) {
        close(sockets[0]);
        if (dup2(sockets[1], STDIN_FILENO) < 0 || dup2(sockets[1], STDOUT_FILENO) < 0) _exit(1);
        execl("/usr/bin/md5sum", "md5sum", static_cast<char *>(nullptr));
        _exit(1);
    }
    close(sockets[1]);
    int sock = sockets[0];
    if (pid < 0) { close(sock); return false; }
    char buffer[32768];
    off_t left = size - digest_size;
    bool ok = true;
    while (ok && left > 0) {
        size_t n = left < off_t(sizeof(buffer)) ? size_t(left) : sizeof(buffer);
        if (!read_at(fd, start, buffer, n)) { ok = false; break; }
        size_t discard = skip < n ? skip : n;
        if (copy && fwrite(buffer + discard, 1, n-discard, copy) != n-discard) { ok = false; break; }
        skip -= discard;
        for (size_t sent = 0; sent < n;) {
            ssize_t count = send(sock, buffer + sent, n - sent, MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            sent += count;
        }
        left -= n;
        start += n;
    }
    shutdown(sock, SHUT_WR);
    char actual[digest_size];
    for (size_t used = 0; ok && used < sizeof(actual);) {
        ssize_t n = read(sock, actual + used, sizeof(actual) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        used += n;
    }
    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    // The web server ignores SIGCHLD, so the kernel may already have reaped
    // md5sum. Its digest is emitted only after it has consumed the input.
    const bool finished = waited == pid ? WIFEXITED(status) && WEXITSTATUS(status) == 0
                                        : waited < 0 && errno == ECHILD;
    close(sock);
    return ok && finished &&
           memcmp(expected, actual, sizeof(actual)) == 0;
}

inline bool verify_bundle(int fd, FILE *payload = nullptr, bool allow_recovery = false)
{
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > max_bundle) return false;
    off_t start = 0, size = st.st_size;
    uint8_t header[30];
    if (!read_at(fd, 0, header, sizeof(header))) return false;
    if (memcmp(header, "PK\003\004", 4) == 0) {
        // The release builder puts the stored application first with no extra
        // fields or data descriptor. The ZIP comment checksums the entire
        // archive, including the stock flash image, checksums and directory.
        char tag[sizeof(release_tag)-1], name[sizeof(member)-1];
        if (size < off_t(digest_size + sizeof(tag)) ||
            !read_at(fd, size-digest_size-sizeof(tag), tag, sizeof(tag)) || memcmp(tag, release_tag, sizeof(tag)) ||
            !checked_region(fd, 0, size) ||
            header[6] || header[7] || header[8] || header[9] ||
            header[26] != sizeof(name) || header[27] || header[28] || header[29] ||
            memcmp(header+18, header+22, 4) ||
            !read_at(fd, sizeof(header), name, sizeof(name)) || memcmp(name, member, sizeof(name))) return false;
        start = sizeof(header) + sizeof(name);
        size = uint32_t(header[18]) | uint32_t(header[19]) << 8 |
               uint32_t(header[20]) << 16 | uint32_t(header[21]) << 24;
        if (size > st.st_size-start) return false;
    } else if (!allow_recovery) return false;

    char tag[sizeof(recovery_tag)-1];
    return read_at(fd, start, tag, sizeof(tag)) && !memcmp(tag, recovery_tag, sizeof(tag)) &&
           checked_region(fd, start, size, payload, sizeof(tag));
}
}
