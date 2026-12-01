#include "pipeline.h"
#include "camera_app/APC_Media_Backend.h"
#include "camera_app/calibration.h"
#include "camera_app/directories.h"
#include "camera_app/live_video_server.h"
#include "camera_app/log.h"
#include "camera_app/mp4.h"
#include "camera_app/rtsp.h"
#include "camera_app/still.h"
#include "camera_app/video_metadata.h"
#include "apcam/target.h"
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <limits.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {
constexpr unsigned fps = 30;
int unsupported() { errno = ENOTSUP; return -1; }

// Rockchip's controller consumes ISP statistics and submits the next frame's
// exposure, white balance and colour parameters. Start it before STREAMON.
class RgbIsp {
public:
    bool start()
    {
        lib = dlopen("librkaiq.so", RTLD_NOW);
        if (!lib) {
            ca_log("C13 RGB ISP: %s", dlerror());
            return false;
        }
        auto sensor_for = reinterpret_cast<const char *(*)(const char *)>(
            dlsym(lib, "rk_aiq_uapi2_sysctl_getBindedSnsEntNmByVd"));
        auto init = reinterpret_cast<void *(*)(const char *, const char *, void *, void *)>(
            dlsym(lib, "rk_aiq_uapi2_sysctl_init"));
        auto prepare = reinterpret_cast<int (*)(void *, unsigned, unsigned, int)>(
            dlsym(lib, "rk_aiq_uapi2_sysctl_prepare"));
        auto run = reinterpret_cast<int (*)(void *)>(dlsym(lib, "rk_aiq_uapi2_sysctl_start"));
        auto orient = reinterpret_cast<int (*)(void *, bool, bool, int)>(
            dlsym(lib, "rk_aiq_uapi2_setMirrorFlip"));
        stop = reinterpret_cast<decltype(stop)>(dlsym(lib, "rk_aiq_uapi2_sysctl_stop"));
        deinit = reinterpret_cast<decltype(deinit)>(dlsym(lib, "rk_aiq_uapi2_sysctl_deinit"));
        if (!sensor_for || !init || !prepare || !run || !orient || !stop || !deinit) {
            ca_log("C13 RGB ISP: incomplete AIQ API");
            return false;
        }
        const char *sensor = sensor_for("/dev/video22");
        if (!sensor || !(ctx = init(sensor, "/oem/usr/share/iqfiles", nullptr, nullptr)) ||
            prepare(ctx, 0, 0, 0) || run(ctx)) {
            ca_log("C13 RGB ISP failed to start for %s", sensor ? sensor : "/dev/video22");
            return false;
        }
        running = true;
        // The SC500AI tuning profile sets CISFlip=3. The frame converter
        // already applies the selected mount orientation for both cameras.
        if (orient(ctx, false, false, 0)) {
            ca_log("C13 RGB ISP could not clear the sensor mirror/flip");
            return false;
        }
        return true;
    }
    bool apply(const ca_config &cfg)
    {
        using Setter = int (*)(void *, unsigned);
        auto set = [&](const char *name, int percent) {
            auto setter = reinterpret_cast<Setter>(dlsym(lib, name));
            return setter && setter(ctx, (percent * 255 + 50) / 100) == 0;
        };
        bool brightness = set("rk_aiq_uapi2_setBrightness", cfg.brightness);
        bool contrast = set("rk_aiq_uapi2_setContrast", cfg.contrast);
        bool saturation = set("rk_aiq_uapi2_setSaturation", cfg.saturation);
        return brightness && contrast && saturation;
    }
    ~RgbIsp()
    {
        if (running) stop(ctx, false);
        if (ctx) deinit(ctx);
        if (lib) dlclose(lib);
    }
private:
    void *lib{}, *ctx{};
    int (*stop)(void *, bool){};
    void (*deinit)(void *){};
    bool running{};
};

class Media final : public APC_Media_Backend {
public:
    explicit Media(const ca_media_config &cfg) : config(cfg),
        rotate_image(cfg.settings.orientation != CA_MOUNT_INVERTED)
    {
        ca_video_resolution_size(cfg.settings.main_resolution, &widths[0], &heights[0]);
    }
    ~Media() override
    {
        running = false;
        for (auto &s : streams) if (s.worker.joinable()) s.worker.join();
        set_recording(false);
        for (auto &s : streams) s.pipeline.reset();
        if (system_started) C13Pipeline::stop_media();
        ca_live_video_server_close(live);
        ca_rtsp_close(rtsp);
    }
    bool open()
    {
        isp.reset(new RgbIsp);
        if (!isp->start()) {
            isp.reset();
            ca_log("C13 continuing capture without RGB ISP tuning");
        }
        if (isp && !isp->apply(config.settings)) ca_log("C13 RGB image settings failed");
        system_started = C13Pipeline::start_media();
        unsigned thermal_id;
        if (!system_started || ca_rtsp_open(&rtsp, config.rtsp_port, "video1", codec(0), fps) ||
            ca_rtsp_add_video(rtsp, "video2", codec(1), fps, &thermal_id) || thermal_id != 1 ||
            ca_live_video_server_open(&live, 8555)) return false;
        ca_rtsp_add_config_aliases(rtsp, &config.settings);
        if (ca_rtsp_support_proxy(rtsp, &config.settings.support) < 0)
            ca_log("SupportProxy video startup failed: %s", strerror(errno));
        for (unsigned i = 0; i < 2; ++i) {
            auto &s = streams[i];
            s.pipeline.reset(new C13Pipeline);
            if (!open_pipeline(i) ||
                ca_live_video_server_configure(live, i, widths[i], heights[i], fps, codec(i) == CA_VIDEO_H264))
                return false;
        }
        running = true;
        for (unsigned i = 0; i < 2; ++i) streams[i].worker = std::thread(&Media::stream, this, i);
        return true;
    }
    bool ready() const override { return running && streams[0].healthy && streams[1].healthy; }
    int capture_photo(ca_photo_scope scope) override
    {
        if (!running) { errno = ENODATA; return -1; }
        if (ca_mkdir_p_mounted(config.capture_root, 0755) < 0) return -1;
        timespec t{};
        clock_gettime(CLOCK_REALTIME, &t);
        for (unsigned i = (scope == CA_PHOTO_SCOPE_THERMAL); i < 2; ++i) {
            std::vector<uint8_t> image;
            {
                std::lock_guard<std::mutex> guard(streams[i].mutex);
                if (!streams[i].pipeline || !streams[i].pipeline->photo(image)) { errno = EIO; return -1; }
            }
            char path[PATH_MAX];
            if (ca_still_write_jpeg(config.capture_root, i ? 'I' : 'C', image.data(), image.size(),
                                    &t, path, sizeof(path))) return -1;
        }
        return 0;
    }
    int set_recording(bool on) override
    {
        std::lock_guard<std::mutex> lock(record_mutex);
        if (!on) return close_recorders();
        if (streams[0].writer) return 0;
        if (!ready()) { errno = ENODATA; return -1; }
        if (ca_mkdir_p_mounted(config.record_root, 0755) < 0) return -1;
        timespec t{};
        clock_gettime(CLOCK_REALTIME, &t);
        for (unsigned i = 0; i < 2; ++i) {
            auto &s = streams[i];
            char filename[96];
            snprintf(filename, sizeof(filename), "/C13_%lld_%09ld_%s.%s",
                     (long long)t.tv_sec, t.tv_nsec, i ? "thermal" : "rgb", ca_video_recording_extension());
            s.path = std::string(config.record_root) + filename;
            if (ca_mp4_open(&s.writer, s.path.c_str(), widths[i], heights[i], fps, codec(i))) {
                close_recorders();
                return -1;
            }
            // Capture intervals vary; time samples from pts.
            ca_mp4_use_pts_timing(s.writer);
            s.wait_key = true;
        }
        recording_active = true;
        return 0;
    }
    // Lock-free: the control loop polls this while a worker may be in recording I/O.
    bool recording() const override { return recording_active; }
    const char *recording_path() const override { return streams[0].path.c_str(); }
    const char *recording_path_at(unsigned index) const override
    {
        return index < 2 ? streams[index].path.c_str() : nullptr;
    }
    int set_zoom(float ratio) override { return ratio == 1 ? 0 : unsupported(); }
    float zoom() const override { return 1; }
    float hfov(bool thermal) const override { return thermal ? NAN : APCAM_LENS1_FOV_H; }
    unsigned frame_rate(bool) const override { return fps; }
    int set_lens(enum ca_media_lens lens) override { return lens == CA_MEDIA_LENS_WIDE ? 0 : unsupported(); }
    enum ca_media_lens lens() const override { return CA_MEDIA_LENS_WIDE; }
    int set_thermal_main(bool on) override { return on ? unsupported() : 0; }
    bool thermal_main() const override { return false; }
    int autofocus(uint16_t, uint16_t) override { return unsupported(); }
    int manual_focus(int) override { return unsupported(); }
    int set_focus_percent(float) override { return unsupported(); }
    bool thermal_range(ca_thermal_range *) override { return false; }
    int get_thermal_gain(uint8_t *) override { return unsupported(); }
    int set_thermal_gain(uint8_t) override { return unsupported(); }
    int get_thermal_palette(uint8_t *) override { return unsupported(); }
    int set_thermal_palette(uint8_t) override { return unsupported(); }
    int set_inverted(bool on) override
    {
        // Both C13 sensors are upside down in the normal, underslung mount.
        rotate_image = !on;
        return 0;
    }
    int exposure(unsigned, ca_exposure *) override { return unsupported(); }
    int apply_overlay(const ca_config *) override { return 0; } // no overlay to update
    int apply_image(const ca_config *cfg) override
    {
        if (isp && isp->apply(*cfg)) return 0;
        errno = EIO;
        return -1;
    }
private:
    ca_video_codec codec(unsigned i) const
    {
        return i ? config.settings.sub_codec : config.settings.main_codec;
    }
    bool open_pipeline(unsigned i)
    {
        return streams[i].pipeline->open(i, widths[i], heights[i], fps,
            i ? config.settings.sub_bitrate_kbps : config.settings.main_bitrate_kbps, codec(i) == CA_VIDEO_H265);
    }
    void stream(unsigned i)
    {
        auto &s = streams[i];
        std::vector<uint8_t> frame;
        while (running) {
            uint64_t pts;
            bool key;
            {
                std::lock_guard<std::mutex> guard(s.mutex);
                if (!s.pipeline) {
                    s.pipeline.reset(new C13Pipeline);
                    if (!open_pipeline(i))
                        s.pipeline.reset();
                }
                if (s.pipeline && !s.pipeline->video(frame, pts, key, rotate_image.load())) {
                    ca_log("C13 stream %u capture failed; reopening", i);
                    s.pipeline.reset();
                }
                s.healthy = bool(s.pipeline);
            }
            if (!s.healthy) {
                {
                    std::lock_guard<std::mutex> lock(record_mutex);
                    // Capture will reopen. Keep both files open and resume this
                    // encoder at the next independently decodable frame.
                    s.wait_key = true;
                }
                usleep(500000);
                continue;
            }
            // one pose and field of view for every copy of this frame
            const ca_optics optics = ca_optics_sample(i ? CA_CAL_THERMAL : CA_CAL_WIDE, hfov(i), 0);
            ca_live_video_server_publish(live, i, frame.data(), frame.size(), pts, key, &optics);
            ca_rtsp_push_video_timed(rtsp, i, frame.data(), frame.size(), key, &optics, pts);
            std::lock_guard<std::mutex> lock(record_mutex);
            if (key) s.wait_key = false;
            if (s.writer && !s.wait_key &&
                ca_mp4_write_video(s.writer, frame.data(), frame.size(), pts, key, &optics) < 0) {
                ca_log("C13 recording failed: %s", strerror(errno));
                close_recorders();
            }
        }
    }
    int close_recorders()
    {
        int rc = 0;
        for (auto &s : streams) {
            if (s.writer && ca_mp4_close(s.writer)) rc = -1;
            s.writer = nullptr;
        }
        recording_active = false;
        return rc;
    }
    std::unique_ptr<RgbIsp> isp;
    const ca_media_config config;
    unsigned widths[2]{0, APCAM_THERMAL_STREAM_WIDTH};
    unsigned heights[2]{0, APCAM_THERMAL_STREAM_HEIGHT};
    std::atomic<bool> rotate_image;
    struct Stream {
        std::unique_ptr<C13Pipeline> pipeline;
        std::thread worker;
        std::mutex mutex;
        ca_mp4 *writer{};
        std::string path;
        bool wait_key{};
        std::atomic<bool> healthy{false};
    } streams[2];
    bool system_started{};
    std::atomic<bool> running{false}, recording_active{false};
    mutable std::mutex record_mutex;
    ca_live_video_server *live{};
    ca_rtsp *rtsp{};
};
}

std::unique_ptr<APC_Media_Backend> APC_Media_Backend::create(const ca_media_config &config)
{
    std::unique_ptr<Media> media(new Media(config));
    if (!media->open()) return {};
    return media;
}
