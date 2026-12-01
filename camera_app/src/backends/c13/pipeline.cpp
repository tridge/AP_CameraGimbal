#include "pipeline.h"
#include "camera_app/log.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "rk_mpi_mb.h"
#include "rk_mpi_sys.h"
#include "rk_mpi_venc.h"

namespace {
bool sdk(const char *op, int rc)
{
    if (rc) ca_log("C13 %s returned %#x", op, unsigned(rc));
    return !rc;
}

bool ctl(int fd, unsigned long request, void *arg)
{
    int rc;
    do { rc = ioctl(fd, request, arg); } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

class Encoder {
public:
    bool open(int id, bool jpeg, unsigned w, unsigned h, unsigned fps, unsigned kbps, bool use_hevc)
    {
        hevc = use_hevc;
        VENC_CHN_ATTR_S c{};
        static_assert(sizeof(c) == 136 && sizeof(VENC_PACK_S) == 136, "C13 Rockit ABI");
        auto &a = c.stVencAttr;
        a.enType = jpeg ? RK_VIDEO_ID_JPEG : (hevc ? RK_VIDEO_ID_HEVC : RK_VIDEO_ID_AVC);
        a.enPixelFormat = RK_FMT_YUV420SP;
        a.u32MaxPicWidth = a.u32PicWidth = a.u32VirWidth = w;
        a.u32MaxPicHeight = a.u32PicHeight = h;
        a.u32VirHeight = (h + 15U) & ~15U;
        a.bByFrame = RK_TRUE;
        a.u32StreamBufCnt = 2;
        a.u32BufSize = w*h*3/2;
        if (!jpeg) {
            a.u32Profile = hevc ? 0 : 66;
            c.stRcAttr.enRcMode = hevc ? VENC_RC_MODE_H265CBR : VENC_RC_MODE_H264CBR;
            auto &rc = hevc ? c.stRcAttr.stH265Cbr : c.stRcAttr.stH264Cbr;
            // This Rockit version rejects on-demand IDRs. Bound the time a
            // recorder or a newly connected viewer waits for a decodable frame.
            rc.u32Gop = 5;
            rc.u32SrcFrameRateNum = rc.fr32DstFrameRateNum = fps;
            rc.u32SrcFrameRateDen = rc.fr32DstFrameRateDen = rc.u32StatTime = 1;
            rc.u32BitRate = kbps;
        }
        if (!sdk("CreateChn", RK_MPI_VENC_CreateChn(id, &c))) return false;
        channel = id;
        VENC_RECV_PIC_PARAM_S r{};
        r.s32RecvPicNum = jpeg ? 1 : -1;
        receiving = sdk("StartRecvFrame", RK_MPI_VENC_StartRecvFrame(channel, &r));
        return receiving;
    }

    bool encode(VIDEO_FRAME_INFO_S &input, std::vector<uint8_t> &out, bool &key)
    {
        if (!sdk("SendFrame", RK_MPI_VENC_SendFrame(channel, &input, 1000))) return false;
        VENC_PACK_S pack{};
        VENC_STREAM_S stream{};
        stream.pstPack = &pack;
        stream.u32PackCount = 1;
        if (!sdk("GetStream", RK_MPI_VENC_GetStream(channel, &stream, 1500))) return false;
        // The SDK maps the sub-block. pack.u32Offset addresses the parent ring.
        auto *p = static_cast<uint8_t *>(RK_MPI_MB_Handle2VirAddr(pack.pMbBlk));
        bool ok = p && stream.u32PackCount == 1 && pack.u32Len &&
                  pack.u32Len <= RK_MPI_MB_GetSize(pack.pMbBlk);
        if (ok) out.assign(p, p + pack.u32Len);
        key = false;
        if (ok) {
            for (size_t i = 2; i+1 < out.size(); ++i) {
                if (out[i-2] || out[i-1] || out[i] != 1) continue;
                unsigned type = hevc ? (out[i+1] >> 1) & 63 : out[i+1] & 31;
                if (hevc ? (type >= 16 && type <= 21) : type == 5) {
                    key = true;
                    break;
                }
            }
        }
        return sdk("ReleaseStream", RK_MPI_VENC_ReleaseStream(channel, &stream)) && ok;
    }

    ~Encoder() { close(); }
    void close()
    {
        if (receiving) RK_MPI_VENC_StopRecvFrame(channel);
        if (channel >= 0) RK_MPI_VENC_DestroyChn(channel);
        channel = -1;
        receiving = false;
    }
private:
    int channel{-1};
    bool hevc{}, receiving{};
};
}

struct C13Pipeline::State {
    int fd{-1};
    unsigned stream{}, width{}, height{}, fps{}, pitch{}, sw{}, sh{}, count{};
    v4l2_buf_type type{V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
    struct { uint8_t *data{}; size_t length{}; } buffers[4];
    bool streaming{}, have_image{};
    VIDEO_FRAME_INFO_S input{};
    uint8_t *pixels{};
    std::vector<unsigned> xmap;
    Encoder encoder;
    ~State()
    {
        encoder.close();
        if (streaming) ctl(fd, VIDIOC_STREAMOFF, &type);
        for (auto &b : buffers) if (b.data) munmap(b.data, b.length);
        if (fd >= 0) close(fd);
        if (input.stVFrame.pMbBlk) RK_MPI_SYS_MmzFree(input.stVFrame.pMbBlk);
    }
    bool queue(unsigned index)
    {
        v4l2_plane plane{};
        v4l2_buffer b{};
        b.type = type; b.memory = V4L2_MEMORY_MMAP; b.index = index;
        b.length = 1; b.m.planes = &plane;
        return ctl(fd, VIDIOC_QBUF, &b);
    }
    void convert(const uint8_t *src, bool rotate)
    {
        for (unsigned y = 0; y < height; ++y) {
            unsigned sy = y*sh/height;
            const uint8_t *row = src + sy*pitch;
            unsigned dy = rotate ? height - 1 - y : y;
            uint8_t *dst = pixels + dy*width;
            if (!rotate && stream == 0 && sw == width) memcpy(dst, row, width);
            else for (unsigned x = 0; x < width; ++x) {
                unsigned sx = xmap[rotate ? width - 1 - x : x];
                dst[x] = row[sx*(stream ? 2 : 1)];
            }
            if (y & 1) continue;
            dst = pixels + (input.stVFrame.u32VirHeight+dy/2)*width;
            if (!stream) row = src + (sh+sy/2)*pitch;
            for (unsigned x = 0; x < width; x += 2) {
                unsigned pos = xmap[rotate ? width - 2 - x : x] & ~1U;
                dst[x] = stream ? row[2*pos+1] : row[pos];
                dst[x+1] = stream ? row[2*pos+3] : row[pos+1];
            }
        }
    }
};

C13Pipeline::C13Pipeline() : s(new State) {}
C13Pipeline::~C13Pipeline() = default;
bool C13Pipeline::start_media() { return sdk("SYS_Init", RK_MPI_SYS_Init()); }
void C13Pipeline::stop_media() { RK_MPI_SYS_Exit(); }

bool C13Pipeline::open(unsigned stream, unsigned w, unsigned h, unsigned fps, unsigned kbps, bool hevc)
{
    State &v = *s;
    v.stream = stream; v.width = w; v.height = h; v.fps = fps;
    v.fd = ::open(stream ? "/dev/video0" : "/dev/video22", O_RDWR|O_NONBLOCK|O_CLOEXEC);
    v4l2_format f{}; f.type = v.type;
    if (v.fd < 0 || !ctl(v.fd, VIDIOC_G_FMT, &f)) return false;
    // On a factory cold boot rkcif has no capture format until its first consumer sets it.
    if (stream && !f.fmt.pix_mp.pixelformat) {
        f.fmt.pix_mp.width = 640;
        f.fmt.pix_mp.height = 512;
        f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUYV;
        f.fmt.pix_mp.field = V4L2_FIELD_NONE;
        if (!ctl(v.fd, VIDIOC_S_FMT, &f)) {
            ca_log("C13 thermal capture format: %s", strerror(errno));
            return false;
        }
    }
    const auto &p = f.fmt.pix_mp;
    v.pitch = p.plane_fmt[0].bytesperline; v.sw = p.width; v.sh = p.height;
    if (p.pixelformat != (stream ? V4L2_PIX_FMT_YUYV : V4L2_PIX_FMT_NV12) ||
        p.num_planes != 1 || v.sw < w || v.sh < h || ((v.sw|v.sh|w|h)&1) ||
        v.sw > 4096 || v.sh > 4096 || v.pitch < v.sw*(stream ? 2U : 1U)) return false;
    v.xmap.resize(w);
    for (unsigned x = 0; x < w; ++x) v.xmap[x] = x*v.sw/w;
    v4l2_requestbuffers req{}; req.count = 3; req.type = v.type; req.memory = V4L2_MEMORY_MMAP;
    if (!ctl(v.fd, VIDIOC_REQBUFS, &req) || !req.count || req.count > 4) return false;
    v.count = req.count;
    for (unsigned i = 0; i < req.count; ++i) {
        v4l2_plane plane{}; v4l2_buffer b{};
        b.type = v.type; b.memory = V4L2_MEMORY_MMAP; b.index = i; b.length = 1; b.m.planes = &plane;
        if (!ctl(v.fd, VIDIOC_QUERYBUF, &b)) return false;
        void *map = mmap(nullptr, plane.length, PROT_READ|PROT_WRITE, MAP_SHARED, v.fd, plane.m.mem_offset);
        if (map == MAP_FAILED) return false;
        v.buffers[i] = {static_cast<uint8_t *>(map), plane.length};
        if (!v.queue(i)) return false;
    }
    if (!ctl(v.fd, VIDIOC_STREAMON, &v.type)) return false;
    v.streaming = true;
    auto &in = v.input.stVFrame;
    in.u32VirHeight = (h + 15U) & ~15U;
    if (!sdk("MmzAlloc", RK_MPI_SYS_MmzAlloc(&in.pMbBlk, nullptr, nullptr, w*in.u32VirHeight*3/2))) return false;
    v.pixels = static_cast<uint8_t *>(RK_MPI_MB_Handle2VirAddr(in.pMbBlk));
    if (!v.pixels) return false;
    if (in.u32VirHeight != h) {
        memset(v.pixels + w*h, 16, w*(in.u32VirHeight-h));
        memset(v.pixels + w*(in.u32VirHeight+h/2), 128, w*(in.u32VirHeight-h)/2);
    }
    in.u32Width = in.u32VirWidth = w;
    in.u32Height = h;
    in.enPixelFormat = RK_FMT_YUV420SP;
    in.enField = VIDEO_FIELD_FRAME;
    return v.encoder.open(stream, false, w, h, fps, kbps, hevc);
}


bool C13Pipeline::video(std::vector<uint8_t> &frame, uint64_t &pts, bool &key, bool rotate)
{
    State &v = *s;
    pollfd pfd{v.fd, POLLIN, 0};
    int r;
    do { r = poll(&pfd, 1, 1500); } while (r < 0 && errno == EINTR);
    if (r <= 0) return false;
    v4l2_buffer b{}; v4l2_plane plane{};
    b.type = v.type; b.memory = V4L2_MEMORY_MMAP; b.length = 1; b.m.planes = &plane;
    if (!ctl(v.fd, VIDIOC_DQBUF, &b) || b.index >= v.count) return false;
    bool valid = !(b.flags & V4L2_BUF_FLAG_ERROR) && plane.bytesused <= v.buffers[b.index].length &&
        plane.data_offset <= plane.bytesused && uint64_t(v.pitch)*(v.stream ? v.sh : v.sh+v.sh/2)
        <= plane.bytesused-plane.data_offset;
    if (valid) v.convert(v.buffers[b.index].data + plane.data_offset, rotate);
    if (!v.queue(b.index) || !valid) return false;
    pts = uint64_t(b.timestamp.tv_sec)*1000000 + b.timestamp.tv_usec;
    v.input.stVFrame.u64PTS = pts;
    v.have_image = true;
    return v.encoder.encode(v.input, frame, key);
}

bool C13Pipeline::photo(std::vector<uint8_t> &jpeg)
{
    State &v = *s;
    Encoder encoder;
    bool key;
    return v.have_image && encoder.open(2 + v.stream, true, v.width, v.height, v.fps, 0, false) &&
           encoder.encode(v.input, jpeg, key);
}
