#include "pipeline.h"
#include "camera_app/log.h"
#include <unistd.h>
#include <cstring>

namespace
{
constexpr c11_dimensions sensor{3840, 2160}, live{1280, 720};
constexpr uint32_t cap_in = 0x20000100, cap_out = 0x20000001;
constexpr uint32_t proc_in = 0x24000100, intermediate_out = 0x24000001, full_out = 0x24000003;
constexpr uint32_t scale_in = 0x24010100, preview_out = 0x24010001;
constexpr uint32_t avc_in = 0x22000100, jpeg_in = 0x22000300;
bool ok(int32_t result, const char *op)
{
    if (result)
        ca_log("C11 HDAL %s returned %d", op, int(result));
    return !result;
}
#define CHECK(call)                                                                                          \
    do {                                                                                                     \
        if (!ok((call), #call))                                                                              \
            return false;                                                                                    \
    } while (0)
} // namespace

bool C11Pipeline::configure_encoder(Encoder &enc, bool still)
{
    const auto dim = still ? sensor : live;
    CHECK(hd_videoenc_open(still ? jpeg_in : avc_in, still ? 0x22000003 : 0x22000001, &enc.id));
    enc.opened = true;
    c11_enc_path_config config{};
    config.codec_flags = 1;
    config.max_dim = dim;
    config.max_bitrate = 2000000;
    config.buffer_ms = 3000;
    c11_enc_function function{};
    c11_enc_input input{dim, C11_YUV420, 0, 0x10001};
    CHECK(hd_videoenc_set(enc.id, C11_ENC_PATH_CONFIG, &config));
    CHECK(hd_videoenc_set(enc.id, C11_ENC_FUNC_CONFIG, &function));
    CHECK(hd_videoenc_set(enc.id, C11_ENC_IN, &input));
    if (still) {
        c11_enc_jpeg params{};
        params.codec = C11_ENC_JPEG;
        params.quality = 40;
        CHECK(hd_videoenc_set(enc.id, C11_ENC_OUT_ENC_PARAM, &params));
    } else {
        c11_enc_output params{};
        params.codec = C11_ENC_H264;
        params.gop = 30;
        params.profile = 100;
        params.level = 31;
        params.unknown36[1] = 1;
        c11_enc_rate rate{1, 2000000, 30, 1, 16, 40, 10, 17, 40, 10, {0}, 0, -100, {}};
        c11_enc_vui vui{{1, 0, 0, 0, 1, 0}};
        CHECK(hd_videoenc_set(enc.id, C11_ENC_OUT_ENC_PARAM, &params));
        CHECK(hd_videoenc_set(enc.id, C11_ENC_OUT_RATE_CONTROL, &rate));
        CHECK(hd_videoenc_set(enc.id, C11_ENC_OUT_VUI, &vui));
    }
    return true;
}

bool C11Pipeline::open()
{
    CHECK(vendor_isp_init());
    initialized++;
    c11_isp_file tuning{0, "/mnt/app/isp/isp_imx415_hdr_004014_003.cfg"};
    CHECK(vendor_isp_set_ae(C11_ISP_CONFIG_FILE, &tuning));
    CHECK(vendor_isp_set_awb(C11_ISP_CONFIG_FILE, &tuning));
    CHECK(vendor_isp_set_iq(C11_ISP_CONFIG_FILE, &tuning));
    CHECK(vendor_vpe_init());
    initialized++;
    CHECK(hd_common_init(0));
    initialized++;
    c11_memory_config pools{{{0, 1, 10388992, 4, {}},
                             {0, 1, 12446528, 6, {}},
                             {0, 1, 5534528, 5, {}},
                             {0, 1, 3115328, 4, {}},
                             {0, 1, 1387328, 5, {}}}};
    CHECK(hd_common_mem_init(&pools));
    initialized++;
    CHECK(hd_videocap_init());
    initialized++;
    CHECK(hd_videoproc_init());
    initialized++;
    CHECK(hd_videoenc_init());
    initialized++;
    CHECK(hd_videocap_open(0, 0x2000ffff, &cap_ctrl.id));
    cap_ctrl.opened = true;
    c11_cap_driver driver{};
    strcpy(driver.sensor, "nvt_sen_imx415");
    driver.interface_type = 5;
    for (int i = 0; i < 8; ++i)
        driver.lanes[i] = i < 4 ? i : -1;
    uint32_t flags = 0x300;
    CHECK(hd_videocap_set(cap_ctrl.id, C11_CAP_DRIVER, &driver));
    CHECK(hd_videocap_set(cap_ctrl.id, C11_CAP_CTRL, &flags));
    CHECK(hd_videoproc_open(0, 0x2400ffff, &proc_ctrl.id));
    proc_ctrl.opened = true;
    c11_proc_device dev{};
    dev.pipe = 0xfe;
    dev.functions = 0x03030000;
    dev.max_dim = sensor;
    dev.input_format = C11_RAW10;
    dev.frame_rate = 0x10001;
    c11_proc_function func{};
    c11_proc_control ctrl{dev.functions, intermediate_out};
    CHECK(hd_videoproc_set(proc_ctrl.id, C11_PROC_DEV_CONFIG, &dev));
    CHECK(hd_videoproc_set(proc_ctrl.id, C11_PROC_FUNC_CONFIG, &func));
    CHECK(hd_videoproc_set(proc_ctrl.id, C11_PROC_CTRL, &ctrl));
    CHECK(hd_videoproc_open(0, 0x2401ffff, &scale_ctrl.id));
    scale_ctrl.opened = true;
    dev.pipe = 0xf2;
    dev.functions = 0;
    dev.input_format = C11_YUV420;
    ctrl = {0, preview_out};
    CHECK(hd_videoproc_set(scale_ctrl.id, C11_PROC_DEV_CONFIG, &dev));
    CHECK(hd_videoproc_set(scale_ctrl.id, C11_PROC_FUNC_CONFIG, &func));
    CHECK(hd_videoproc_set(scale_ctrl.id, C11_PROC_CTRL, &ctrl));
    CHECK(hd_videocap_open(cap_in, cap_out, &cap.id));
    cap.opened = true;
    c11_cap_input raw{UINT32_MAX, 0x001e0001, sensor, C11_RAW10, 1};
    c11_cap_crop crop{};
    c11_cap_output out{};
    out.pixel_format = C11_RAW10;
    out.flags = 0x20003;
    CHECK(hd_videocap_set(cap.id, C11_CAP_IN, &raw));
    CHECK(hd_videocap_set(cap.id, C11_CAP_CROP, &crop));
    CHECK(hd_videocap_set(cap.id, C11_CAP_OUT, &out));
    const auto open_output = [](Path &path, uint32_t input, uint32_t output, c11_dimensions dim) {
        CHECK(hd_videoproc_open(input, output, &path.id));
        path.opened = true;
        c11_proc_output yuv{};
        yuv.dim = dim;
        yuv.pixel_format = C11_YUV420;
        yuv.frame_rate = 0x10001;
        CHECK(hd_videoproc_set(path.id, C11_PROC_OUT, &yuv));
        return true;
    };
    if (!open_output(intermediate, proc_in, intermediate_out, {2560, 1440}) ||
        !open_output(preview, scale_in, preview_out, live) || !open_output(full, proc_in, full_out, sensor))
        return false;
    if (!configure_encoder(avc, false) || !configure_encoder(jpeg, true))
        return false;
    CHECK(hd_videocap_bind(cap_out, proc_in));
    bound++;
    CHECK(hd_videoproc_bind(intermediate_out, scale_in));
    bound++;
    CHECK(hd_videoproc_bind(preview_out, avc_in));
    bound++;
    CHECK(hd_videoproc_bind(full_out, jpeg_in));
    bound++;
    CHECK(hd_videocap_start(cap.id));
    cap.started = true;
    for (auto p : {&intermediate, &preview, &full}) {
        CHECK(hd_videoproc_start(p->id));
        p->started = true;
    }
    sleep(1);
    CHECK(hd_videoenc_start(avc.id));
    avc.started = true;
    return set_zoom({0});
}

bool C11Pipeline::set_zoom(C11Zoom z)
{
    c11_proc_crop crop{1, {}, z.x(), z.y(), z.width(), z.height()};
    CHECK(hd_videoproc_set(preview.id, C11_PROC_IN_CROP_PSR, &crop));
    CHECK(hd_videoproc_start(preview.id));
    uint32_t region[] = {0, z.x(), z.y(), z.x() + z.width(), z.y() + z.height(), 0, 850, 130, 2};
    CHECK(vendor_isp_set_ae(C11_AE_REGION, region));
    return true;
}

bool C11Pipeline::set_inverted(bool inverted)
{
    // Stock X_MIRROR and Y_MIRROR default to zero. Flip both sensor axes for 180 degrees.
    uint32_t direction[] = {0, inverted, inverted};
    CHECK(vendor_isp_set_common(C11_ISP_MIRROR_FLIP, direction));
    return true;
}

bool C11Pipeline::pull(Encoder &enc, uint32_t codec, std::vector<uint8_t> &data, uint64_t &pts, bool &key)
{
    if (!enc.mapping) {
        CHECK(hd_videoenc_get(enc.id, C11_ENC_BUFINFO, &enc.ring));
        enc.mapping = static_cast<uint8_t *>(hd_common_mem_mmap(0, enc.ring.physical, enc.ring.bytes));
        if (!enc.mapping)
            return false;
    }
    c11_bitstream frame{};
    CHECK(hd_videoenc_pull_out_buf(enc.id, &frame, 2000));
    bool valid = frame.codec == codec && frame.count && frame.count <= 4;
    pts = frame.timestamp;
    key = false;
    data.clear();
    for (unsigned i = 0; valid && i < frame.count; i++) {
        const auto &pack = frame.pack[i];
        uint32_t off = pack.physical - enc.ring.physical;
        valid = pack.physical >= enc.ring.physical && off <= enc.ring.bytes &&
                pack.bytes <= enc.ring.bytes - off && data.size() + pack.bytes <= enc.ring.bytes;
        if (valid) {
            data.insert(data.end(), enc.mapping + off, enc.mapping + off + pack.bytes);
            key |= pack.type == 5;
        }
    }
    CHECK(hd_videoenc_release_out_buf(enc.id, &frame));
    return valid && !data.empty();
}

bool C11Pipeline::video(std::vector<uint8_t> &data, uint64_t &pts, bool &key)
{
    return pull(avc, C11_ENC_H264, data, pts, key);
}

bool C11Pipeline::photo(std::vector<uint8_t> &data)
{
    CHECK(hd_videoenc_start(jpeg.id));
    jpeg.started = true;
    bool key;
    uint64_t pts;
    bool valid = pull(jpeg, C11_ENC_JPEG, data, pts, key);
    if (jpeg.mapping) {
        valid &= ok(hd_common_mem_munmap(jpeg.mapping, jpeg.ring.bytes), "unmap JPEG");
        jpeg.mapping = nullptr;
    }
    CHECK(hd_videoenc_stop(jpeg.id));
    jpeg.started = false;
    return valid && data.size() >= 4 && data[0] == 0xff && data[1] == 0xd8 && data[data.size() - 2] == 0xff &&
           data.back() == 0xd9;
}

C11Pipeline::~C11Pipeline()
{
    for (auto enc : {&jpeg, &avc}) {
        if (enc->mapping)
            hd_common_mem_munmap(enc->mapping, enc->ring.bytes);
        if (enc->started)
            hd_videoenc_stop(enc->id);
    }
    for (auto p : {&full, &preview, &intermediate})
        if (p->started)
            hd_videoproc_stop(p->id);
    if (cap.started)
        hd_videocap_stop(cap.id);
    if (bound >= 4)
        hd_videoproc_unbind(full_out);
    if (bound >= 3)
        hd_videoproc_unbind(preview_out);
    if (bound >= 2)
        hd_videoproc_unbind(intermediate_out);
    if (bound >= 1)
        hd_videocap_unbind(cap_out);
    for (auto enc : {&jpeg, &avc})
        if (enc->opened)
            hd_videoenc_close(enc->id);
    for (auto p : {&full, &preview, &intermediate, &scale_ctrl, &proc_ctrl})
        if (p->opened)
            hd_videoproc_close(p->id);
    if (cap.opened)
        hd_videocap_close(cap.id);
    if (cap_ctrl.opened)
        hd_videocap_close(cap_ctrl.id);
    int32_t (*uninit[])() = {vendor_isp_uninit,  vendor_vpe_uninit,   hd_common_uninit,  hd_common_mem_uninit,
                             hd_videocap_uninit, hd_videoproc_uninit, hd_videoenc_uninit};
    while (initialized)
        uninit[--initialized]();
}
