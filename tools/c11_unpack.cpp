// Copy and checksum a candidate into private launcher storage before extraction.
#include "../include/apcam/c11_bundle.h"

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    int fd = open(argv[1], O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 1;
    FILE *payload = fopen(argv[2], "wb");
    if (!payload) { close(fd); return 1; }
    bool ok = c11::verify_bundle(fd, payload, true);
    if (fclose(payload)) ok = false;
    close(fd);
    if (!ok) unlink(argv[2]);
    return ok ? 0 : 1;
}
