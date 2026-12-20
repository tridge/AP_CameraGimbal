#include "camera_app/mp4.h"
#include "camera_app/video_metadata.h"
#include "camera_app/video_fov.h"
#include <assert.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "camera_app/calibration.h"

// the frame's field of view as an optical sample with no lens calibration
static const ca_optics *fov(float hfov)
{
    static ca_optics sample;
    sample = ca_optics_uncalibrated(hfov);
    return &sample;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Alternate 30 and 60 ms between pictures to exercise a variable-rate encoder.
static uint64_t capture_us(unsigned frame)
{
    return (frame / 2U) * 90000ULL + (frame % 2U) * 30000U;
}

struct stream_file {
    int fd;
    unsigned fragments;
};

static int stream_write(void *opaque, const void *buffer, size_t length)
{
    struct stream_file *output = (stream_file*)(opaque);
    const uint8_t *data = (const uint8_t*)(buffer);

    if (length >= 8 && !memcmp(data + 4, "moof", 4)) {
        auto *tfdt = static_cast<const uint8_t *>(memmem(data, length, "tfdt", 4));
        assert(tfdt && tfdt + 16 <= data + length && tfdt[4] == 1);
        uint64_t timestamp = (uint64_t(be32(tfdt + 8)) << 32) | be32(tfdt + 12);
        assert(timestamp == capture_us(output->fragments) * 9 / 100);
        ++output->fragments;
    }
    while (length != 0U) {
        ssize_t written = write(output->fd, data, length);
        if (written <= 0) return -1;
        data += (size_t)written;
        length -= (size_t)written;
    }
    return 0;
}

/* The closed file must carry a sidx after the moov that covers it to the
 * end, and headers with the final duration, so players need not scan it. */
static void check_index(const char *path, uint64_t ticks)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    uint8_t *file = (uint8_t*)(malloc((size_t)st.st_size));
    int fd = open(path, O_RDONLY);
    assert(file != NULL && fd >= 0 && read(fd, file, (size_t)st.st_size) == st.st_size);
    close(fd);
    size_t pos = 0, moov_end = 0, sidx_at = 0, sidx_end = 0;
    unsigned order = 0;
    while (pos + 8 <= (size_t)st.st_size) {
        uint32_t size = be32(file + pos);
        const uint8_t *type = file + pos + 4;
        assert(size >= 8 && size <= (size_t)st.st_size - pos);
        if (!memcmp(type, "moov", 4)) { assert(order == 1); moov_end = pos + size; }
        if (!memcmp(type, "free", 4)) assert(order == 2 && pos == moov_end);
        if (!memcmp(type, "sidx", 4)) { assert(order == 3); sidx_at = pos; sidx_end = pos + size; }
        if (!memcmp(type, "moof", 4)) assert(order >= 4 && (order > 4 || pos == sidx_end));
        if (order < 5) order++;
        pos += size;
    }
    assert(sidx_at != 0 && sidx_end == moov_end + 64U * 1024U);
    const uint8_t *sidx = file + sidx_at;
    uint32_t sidx_size = be32(sidx);
    assert(sidx[8] == 1 && be32(sidx + 12) == 1 && be32(sidx + 16) == 90000U);
    assert(be32(sidx + 28) == 0 && be32(sidx + 32) == 0); /* first_offset */
    uint64_t covered = sidx_at + sidx_size;
    unsigned count = ((unsigned)sidx[38] << 8) | sidx[39];
    assert(count >= 1);
    uint64_t duration = 0;
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *entry = sidx + 40 + i * 12;
        assert((be32(entry) & 0x80000000U) == 0 && be32(entry + 8) == 0x90000000U);
        covered += be32(entry);
        duration += be32(entry + 4);
    }
    assert(covered == (uint64_t)st.st_size);
    assert(duration == ticks);
    /* mvhd duration in its 1 kHz timescale */
    const uint8_t *mvhd = file + 24 + 8;
    assert(!memcmp(mvhd + 4, "mvhd", 4) && be32(mvhd + 20) == 1000U);
    assert(be32(mvhd + 24) == ticks / 90U);
    free(file);
}

int main(int argc, char **argv)
{
    static const uint8_t standalone_sei[] = {
        0x00, 0x00, 0x00, 0x01, 0x06, 0xe5, 0x01, 0xfc, 0x80
    };
    struct stat st;
    struct ca_mp4 *writer = NULL;
    struct ca_fmp4 *fragmented = NULL;
    struct stream_file output = {.fd = -1};
    char fragmented_path[4096];
    if ((argc != 3 && argc != 4) || stat(argv[1], &st) < 0 || st.st_size <= 0) return 2;
    const bool misb = argc == 4 && !strcmp(argv[3], "misb");
    /* "pts": samples span the 50 ms pts interval, not the nominal 100 ms */
    const bool pts_timing = argc == 4 && !strcmp(argv[3], "pts");
    const uint64_t pts_step = pts_timing ? 50000U : 9000U;
    ca_video_metadata_set_format(misb ? CA_VIDEO_TELEMETRY_MISB : CA_VIDEO_TELEMETRY_APCG);
    uint8_t *data = (uint8_t*)(malloc((size_t)st.st_size));
    int fd = open(argv[1], O_RDONLY);
    if (data == NULL || fd < 0 || read(fd, data, (size_t)st.st_size) != st.st_size) return 3;
    close(fd);
    unlink(argv[2]);
    if (ca_mp4_open(&writer, argv[2], 320, 240, 10) < 0) return 4;
    if (pts_timing) ca_mp4_use_pts_timing(writer);
    if (snprintf(fragmented_path, sizeof(fragmented_path), "%s.fragmented",
                 argv[2]) >= (int)sizeof(fragmented_path)) return 5;
    unlink(fragmented_path);
    output.fd = open(fragmented_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (output.fd < 0 || ca_fmp4_open(&fragmented, 320, 240, 10,
                                     stream_write, &output) < 0) return 6;
    size_t start = 0U, offset = 0U, nal, length;
    unsigned frames = 0U;
    const float hfov_deg = ca_video_hfov(CA_VISIBLE_HFOV_DEG, 2.0f);
    while (ca_annexb_next(data, (size_t)st.st_size, &offset, &nal, &length)) {
        if (length == 0U || (data[nal] & 31U) != 9U || nal <= 4U) continue;
        size_t end = nal - (data[nal - 4U] == 0U ? 4U : 3U);
        ca_metadata_set_position(-353632610 + (int32_t)frames, 1491652300,
                                  620.25f, 36.5f, 1.25f);
        ca_metadata_set_vehicle_attitude(0.1f, -0.2f, 0.3f);
        ca_metadata_set_gimbal_attitude(0.0f, -0.5f, 0.25f);
        ca_metadata_set_zoom(2.0f);
        if (ca_mp4_write_video(writer, data + start, end - start, frames * pts_step, frames == 0U, fov(hfov_deg)) < 0 ||
            ca_fmp4_write_video(fragmented, data + start, end - start, capture_us(frames), frames == 0U, fov(hfov_deg)) < 0) return 7;
        start = end;
        frames++;
        if (frames == 10U && getenv("CA_TEST_MP4_PAUSE") != NULL) {
            printf("READY active recording HFOV %.4f\n", (double)hfov_deg);
            fflush(stdout);
            if (getchar() == EOF) _exit(0);
        }
    }
    ca_metadata_set_position(-353632610 + (int32_t)frames, 1491652300,
                              620.25f, 36.5f, 1.25f);
    if (ca_mp4_write_video(writer, data + start, (size_t)st.st_size - start, frames * pts_step, false, fov(hfov_deg)) < 0 ||
        ca_fmp4_write_video(fragmented, data + start, (size_t)st.st_size - start, capture_us(frames), false, fov(hfov_deg)) < 0 ||
        ca_mp4_write_video(writer, standalone_sei, sizeof(standalone_sei), 0, false, fov(hfov_deg)) < 0) return 8;
    if (getenv("CA_TEST_MP4_PAUSE") != NULL) {
        puts("READY unclosed recording");
        fflush(stdout);
        if (getchar() == EOF) _exit(0);
    }
    if (ca_mp4_close(writer) < 0 || ca_fmp4_close(fragmented) < 0 ||
        fsync(output.fd) < 0 || close(output.fd) < 0) return 8;
    assert(output.fragments == frames + 1);
    assert(frames > 0U); /* fixture must contain per-frame AUDs */
    free(data);
    /* the final access unit is written after the AUD loop counted frames;
     * with pts timing only the first sample keeps the nominal duration */
    if (!misb) check_index(argv[2], pts_timing ? 9000U + frames * 4500ULL : (frames + 1ULL) * 9000U);
    puts(pts_timing ? "PASS H.264 MP4 pts-timed sample durations" : misb ? "PASS MISB MPEG-TS and compatible fragmented-MP4 preview muxing" :
                "PASS H.264 MP4 and fragmented-MP4 muxing");
    return 0;
}
