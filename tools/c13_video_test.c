// Capture from a Rockchip V4L2 output without changing its configured format.
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int ctl(int fd, unsigned long op, void *arg)
{
    int rc;
    do { rc = ioctl(fd, op, arg); } while (rc < 0 && errno == EINTR);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3) return 2;
    int fd = open(argv[1], O_RDWR | O_NONBLOCK);
    if (fd < 0) { perror("open video"); return 1; }
    struct v4l2_capability cap = {0};
    struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
    int result = 1, streaming = 0;
    void *maps[4] = {0};
    size_t sizes[4] = {0};
    if (ctl(fd, VIDIOC_QUERYCAP, &cap) || ctl(fd, VIDIOC_G_FMT, &fmt)) { perror("query"); goto done; }
    struct v4l2_pix_format_mplane *pix = &fmt.fmt.pix_mp;
    printf("%s %s %ux%u %.4s planes=%u bytes=%u\n", cap.driver, cap.card,
           pix->width, pix->height, (char *)&pix->pixelformat, pix->num_planes,
           pix->plane_fmt[0].sizeimage);
    if (argc == 2) { result = 0; goto done; }
    if (strcmp(argv[2], "capture") || pix->num_planes != 1 || !pix->width ||
        pix->plane_fmt[0].sizeimage > 8*1024*1024) goto done;
    struct v4l2_requestbuffers req = {.count=3, .type=fmt.type, .memory=V4L2_MEMORY_MMAP};
    if (ctl(fd, VIDIOC_REQBUFS, &req)) { perror("REQBUFS"); goto done; }
    if (!req.count || req.count > 4) goto done;
    struct v4l2_plane plane;
    struct v4l2_buffer b = {.type=fmt.type, .memory=V4L2_MEMORY_MMAP, .length=1, .m.planes=&plane};
    for (unsigned i=0; i<req.count; i++) {
        memset(&plane, 0, sizeof(plane)); b.index=i;
        if (ctl(fd, VIDIOC_QUERYBUF, &b)) { perror("QUERYBUF"); goto done; }
        sizes[i]=plane.length;
        maps[i]=mmap(NULL, plane.length, PROT_READ|PROT_WRITE, MAP_SHARED, fd, plane.m.mem_offset);
        if (maps[i]==MAP_FAILED || ctl(fd, VIDIOC_QBUF,&b)) { perror("map/queue"); goto done; }
    }
    if (ctl(fd, VIDIOC_STREAMON, &fmt.type)) { perror("STREAMON"); goto done; }
    streaming=1;
    for (unsigned i=0; i<10; i++) {
        struct pollfd p={.fd=fd,.events=POLLIN};
        if (poll(&p,1,2500)<=0 || ctl(fd, VIDIOC_DQBUF,&b)) { fprintf(stderr,"frame timeout or dequeue error\n"); goto done; }
        if ((b.flags & V4L2_BUF_FLAG_ERROR) || b.index>=req.count || plane.bytesused>sizes[b.index] ||
            plane.bytesused<=plane.data_offset) goto done;
        uint32_t hash=2166136261u;
        const uint8_t *bytes=maps[b.index];
        for (size_t j=plane.data_offset;j<plane.bytesused;j+=37) hash=(hash^bytes[j])*16777619u;
        printf("frame %u timestamp %ld.%06ld bytes %u sample hash %08x\n",b.sequence,
               (long)b.timestamp.tv_sec,(long)b.timestamp.tv_usec,plane.bytesused,hash);
        if (ctl(fd,VIDIOC_QBUF,&b)) { perror("requeue"); goto done; }
    }
    result=0;
done:
    if (streaming && ctl(fd, VIDIOC_STREAMOFF,&fmt.type)) { perror("STREAMOFF"); result=1; }
    for (unsigned i=0;i<4;i++) if (maps[i] && maps[i]!=MAP_FAILED) munmap(maps[i],sizes[i]);
    close(fd);
    return result;
}
