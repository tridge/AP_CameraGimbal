// Stream the board-specific application package using the OEM zlib. No archive
// paths refer to the boot hook, SSH keys, configuration or device files.
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int (*gz_read)(void *, void *, unsigned);
static bool read_exact(void *stream, void *buffer, unsigned size)
{
    return gz_read(stream, buffer, size) == (int)size;
}

static bool ascii_alnum(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static bool valid_asset(const char *name)
{
    if (strncmp(name, "webroot/", 8)) return false;
    const char *asset = name + 8;
    if (!ascii_alnum((unsigned char)*asset) || strstr(asset, "..")) return false;
    for (const char *c = asset; *c; ++c)
        if (!ascii_alnum((unsigned char)*c) && !strchr("-._", *c)) return false;
    const char *ext = strrchr(asset, '.');
    return ext && (!strcmp(ext, ".js") || !strcmp(ext, ".css") || !strcmp(ext, ".html") || !strcmp(ext, ".txt"));
}

static bool process(void *stream, bool unpack)
{
    static const char magic[] = "APCAM-C13-HW1.0\1";
    static const char *const required[] = {
        "camera-app", "c13-web", "c13-sensor-web", "c13-temperatures", "c13-thermal-frame",
        "webroot/live.js", "webroot/style.css", "webroot/status-actions.html"
    };
    char buffer[8192], names[128][96];
    unsigned count = 0, seen = 0, total = 0;
    if (!read_exact(stream, buffer, sizeof(magic)-1) || memcmp(buffer, magic, sizeof(magic)-1)) return false;
    if (unpack && mkdir("webroot", 0755)) return false;
    for (;;) {
        uint8_t header[5];
        if (!read_exact(stream, header, sizeof(header))) return false;
        uint32_t size = header[1] | ((uint32_t)header[2]<<8) | ((uint32_t)header[3]<<16) | ((uint32_t)header[4]<<24);
        unsigned len = header[0];
        if (!len) return !size && seen == (1U << (sizeof(required)/sizeof(required[0]))) - 1 &&
                          gz_read(stream, buffer, 1) == 0;
        if (count == 128 || len >= sizeof(names[0]) || size == 0 || size > 2*1024*1024 ||
            (total += size) > 4*1024*1024) return false;
        char *name = names[count];
        if (!read_exact(stream, name, len) || memchr(name, 0, len)) return false;
        name[len] = 0;
        for (unsigned i = 0; i < count; ++i) if (!strcmp(name, names[i])) return false;
        ++count;
        bool program = false;
        for (unsigned i = 0; i < sizeof(required)/sizeof(required[0]); ++i) {
            if (!strcmp(name, required[i])) {
                seen |= 1U << i;
                program = i < 5;
            }
        }
        if (!program && !valid_asset(name)) return false;
        int fd = -1;
        if (unpack) {
            fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, program ? 0755 : 0644);
            if (fd < 0) return false;
        }
        for (unsigned left = size; left;) {
            unsigned n = left < sizeof(buffer) ? left : sizeof(buffer);
            if (!read_exact(stream, buffer, n) ||
                (program && left == size && (n < 20 || memcmp(buffer, "\177ELF\1\1", 6) ||
                                             buffer[18] != 40 || buffer[19] != 0)) ||
                (fd >= 0 && write(fd, buffer, n) != (ssize_t)n)) {
                if (fd >= 0) close(fd);
                return false;
            }
            left -= n;
        }
        if (fd >= 0 && close(fd)) return false;
    }
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[1], "check") && strcmp(argv[1], "unpack"))) return 2;
    void *lib = dlopen("libz.so.1", RTLD_NOW);
    if (!lib) return 1;
    void *(*gz_open)(const char *, const char *) = dlsym(lib, "gzopen");
    int (*gz_close)(void *) = dlsym(lib, "gzclose");
    int (*gz_direct)(void *) = dlsym(lib, "gzdirect");
    gz_read = dlsym(lib, "gzread");
    if (!gz_open || !gz_close || !gz_direct || !gz_read) return 1;
    void *stream = gz_open(argv[2], "rb");
    if (!stream) return 1;
    bool ok = !gz_direct(stream) && process(stream, !strcmp(argv[1], "unpack"));
    return gz_close(stream) == 0 && ok ? 0 : 1;
}
