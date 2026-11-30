// Capture the current WN2640 DVP presentation frame. Its YUYV samples carry
// palette colours, so export the negotiated byte layout separately from PNG.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <png.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

enum { WIDTH = 640, HEIGHT = 512, MAX_BUFFERS = 4 };
static int ctl(int fd, unsigned long request, void *data)
{
    int rc;
    do { rc = ioctl(fd, request, data); } while (rc < 0 && errno == EINTR);
    return rc;
}

static int capture(uint8_t *out, struct v4l2_pix_format_mplane *format)
{
    int fd = open("/dev/video0", O_RDWR | O_NONBLOCK);
    if (fd < 0) return -1;
    struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
    struct v4l2_pix_format_mplane *pix = &fmt.fmt.pix_mp;
    void *maps[MAX_BUFFERS] = {0};
    size_t sizes[MAX_BUFFERS] = {0};
    int rc = -1, streaming = 0;
    if (ctl(fd, VIDIOC_G_FMT, &fmt) || pix->width != WIDTH || pix->height != HEIGHT ||
        pix->num_planes != 1 || pix->pixelformat != V4L2_PIX_FMT_YUYV) goto done;
    *format = *pix;
    size_t stride = pix->plane_fmt[0].bytesperline;
    if (stride < WIDTH * 2 || stride > 8192) goto done;
    struct v4l2_requestbuffers req = {.count = 3, .type = fmt.type, .memory = V4L2_MEMORY_MMAP};
    if (ctl(fd, VIDIOC_REQBUFS, &req) || !req.count || req.count > MAX_BUFFERS) goto done;
    struct v4l2_plane plane = {0};
    struct v4l2_buffer buf = {.type = fmt.type, .memory = req.memory, .length = 1, .m.planes = &plane};
    for (unsigned i = 0; i < req.count; i++) {
        buf.index = i;
        if (ctl(fd, VIDIOC_QUERYBUF, &buf)) goto done;
        sizes[i] = plane.length;
        maps[i] = mmap(NULL, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, plane.m.mem_offset);
        if (maps[i] == MAP_FAILED || ctl(fd, VIDIOC_QBUF, &buf)) goto done;
    }
    if (ctl(fd, VIDIOC_STREAMON, &fmt.type)) goto done;
    streaming = 1;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, 2500) <= 0 || ctl(fd, VIDIOC_DQBUF, &buf) ||
        buf.index >= req.count || (buf.flags & V4L2_BUF_FLAG_ERROR) ||
        plane.bytesused > sizes[buf.index] || plane.data_offset > plane.bytesused ||
        plane.bytesused - plane.data_offset < (HEIGHT-1)*stride + WIDTH*2) goto done;
    const uint8_t *src = (const uint8_t *)maps[buf.index] + plane.data_offset;
    for (unsigned y = 0; y < HEIGHT; y++) memcpy(out + y*WIDTH*2, src + y*stride, WIDTH*2);
    rc = 0;
done:
    if (streaming && ctl(fd, VIDIOC_STREAMOFF, &fmt.type)) rc = -1;
    for (unsigned i = 0; i < MAX_BUFFERS; i++)
        if (maps[i] && maps[i] != MAP_FAILED) munmap(maps[i], sizes[i]);
    close(fd);
    return rc;
}

static uint8_t clamp(int x)
{
    return x < 0 ? 0 : x > 255 ? 255 : x;
}

static int write_png(const uint8_t *yuyv, const struct v4l2_pix_format_mplane *format)
{
    // The V4L2 default for YUV is limited range except for JPEG colourspace.
    int full = format->quantization == V4L2_QUANTIZATION_FULL_RANGE ||
               (!format->quantization && format->colorspace == V4L2_COLORSPACE_JPEG);
    int enc = format->ycbcr_enc;
    if (!enc) enc = format->colorspace == V4L2_COLORSPACE_REC709 ? V4L2_YCBCR_ENC_709 : V4L2_YCBCR_ENC_601;
    if (enc != V4L2_YCBCR_ENC_601 && enc != V4L2_YCBCR_ENC_709) return -1;
    const int is709 = enc == V4L2_YCBCR_ENC_709;
    const int rv = full ? (is709 ? 403 : 359) : (is709 ? 459 : 409);
    const int gu = full ? (is709 ? 48 : 88) : (is709 ? 55 : 100);
    const int gv = full ? (is709 ? 120 : 183) : (is709 ? 136 : 208);
    const int bu = full ? (is709 ? 475 : 454) : (is709 ? 541 : 516);
    void *lib = dlopen("libpng16.so.16", RTLD_NOW);
    if (!lib) return -1;
    int (*write_image)(png_imagep, FILE *, int, const void *, png_int_32, const void *) =
        dlsym(lib, "png_image_write_to_stdio");
    uint8_t *rgb = malloc(WIDTH * HEIGHT * 3);
    if (!rgb || !write_image) { free(rgb); dlclose(lib); return -1; }
    for (unsigned i = 0; i < WIDTH * HEIGHT; i += 2) {
        int u = yuyv[i*2+1] - 128, v = yuyv[i*2+3] - 128;
        for (unsigned j = 0; j < 2; j++) {
            int y = full ? 256 * yuyv[(i+j)*2] : 298 * (yuyv[(i+j)*2] - 16);
            rgb[(i+j)*3] = clamp((y + rv*v + 128) >> 8);
            rgb[(i+j)*3+1] = clamp((y - gu*u - gv*v + 128) >> 8);
            rgb[(i+j)*3+2] = clamp((y + bu*u + 128) >> 8);
        }
    }
    png_image image = {.version = PNG_IMAGE_VERSION, .width = WIDTH, .height = HEIGHT,
                       .format = PNG_FORMAT_RGB};
    int ok = write_image(&image, stdout, 0, rgb, 0, NULL);
    free(rgb);
    dlclose(lib);
    return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "png") && strcmp(argv[1], "yuyv"))) return 2;
    uint8_t *frame = malloc(WIDTH * HEIGHT * 2);
    int rc = -1;
    struct v4l2_pix_format_mplane format = {0};
    if (frame && capture(frame, &format) == 0) {
        if (!strcmp(argv[1], "png")) rc = write_png(frame, &format);
        else if (fwrite(frame, 1, WIDTH*HEIGHT*2, stdout) == WIDTH*HEIGHT*2) rc = 0;
    }
    free(frame);
    return rc || fflush(stdout);
}
