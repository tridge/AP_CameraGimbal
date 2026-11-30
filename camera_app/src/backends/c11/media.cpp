#include "pipeline.h"
#include "camera_app/APC_Media_Backend.h"
#include "camera_app/calibration.h"
#include "camera_app/directories.h"
#include "camera_app/live_video_server.h"
#include "camera_app/log.h"
#include "camera_app/mp4.h"
#include "camera_app/rtsp.h"
#include "camera_app/metadata.h"
#include "camera_app/still.h"
#include "camera_app/video_metadata.h"
#include "camera_app/video_fov.h"
#include "apcam/target.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <limits.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace
{
constexpr unsigned width = 1280, height = 720, fps = 30;
int unsupported()
{
    errno = ENOTSUP;
    return -1;
}

bool card_directory(const char *root)
{
    struct stat sd{}, parent{};
    if (stat("/mnt/sd", &sd) || stat("/mnt", &parent) || sd.st_dev == parent.st_dev) {
        errno = ENODEV;
        return false;
    }
    return ca_mkdir_p_mounted(root, 0755) == 0;
}

std::string media_path(const char *root, const char *extension)
{
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    char name[80];
    snprintf(name, sizeof(name), "/C11_%lld_%09ld.%s", (long long)t.tv_sec, t.tv_nsec, extension);
    return std::string(root) + name;
}

class Media final : public APC_Media_Backend
{
  public:
    explicit Media(const ca_media_config &config) : config(config) {}
    ~Media() override
    {
        stopping = true;
        if (worker.joinable())
            worker.join();
        set_recording(false);
        ca_live_video_server_close(live);
        ca_rtsp_close(rtsp);
    }
    bool open()
    {
        if (!pipeline.open() || ca_rtsp_open(&rtsp, config.rtsp_port, "video1", CA_VIDEO_H264, fps) < 0 ||
            ca_rtsp_add_alias(rtsp, 0, "stream=0") < 0 || ca_live_video_server_open(&live, 8555) < 0 ||
            ca_live_video_server_configure(live, 0, width, height, fps, true) < 0)
            return false;
        ca_rtsp_add_config_aliases(rtsp, &config.settings);
        if (ca_rtsp_support_proxy(rtsp, &config.settings.support) < 0)
            ca_log("C11 SupportProxy video startup failed: %s", strerror(errno));
        std::vector<uint8_t> first;
        uint64_t pts;
        bool key;
        if (!pipeline.video(first, pts, key))
            return false;
        healthy = true;
        worker = std::thread(&Media::stream, this);
        return true;
    }
    bool ready() const override { return healthy; }
    int capture_photo(ca_photo_scope) override
    {
        if (!ready() || !card_directory(config.capture_root))
            return -1;
        std::vector<uint8_t> image;
        {
            // The stream worker yields the pipeline while a photo is waiting.
            ++photo_waiting;
            std::lock_guard<std::mutex> guard(pipeline_lock);
            --photo_waiting;
            if (!apply_flip() || !pipeline.photo(image)) {
                errno = EIO;
                return -1;
            }
        }
        timespec captured_at{};
        clock_gettime(CLOCK_REALTIME, &captured_at);
        // The JPEG is always the full-sensor frame; the live zoom crop never
        // applies to it, so tag it 1x rather than the live stream's zoom.
        ca_metadata meta;
        ca_metadata_snapshot(&meta);
        // a caller-supplied pose must already carry the lens calibration
        meta = ca_optics_from_pose(CA_CAL_WIDE, 0, meta).pose;
        meta.zoom = 1.0f;
        meta.hfov_deg = ca_lens1_hfov(1.0f);
        // Shared writer adds EXIF/XMP capture time and defers the fsync off
        // this thread, matching the other backends.
        char path[PATH_MAX];
        if (ca_still_write_jpeg(config.capture_root, 'C', image.data(), image.size(),
                                &captured_at, path, sizeof(path), &meta) != 0) {
            ca_log("C11 JPEG write failed: %s", strerror(errno));
            return -1;
        }
        ca_log("C11 captured %s (%zu bytes)", path, image.size());
        return 0;
    }
    int set_recording(bool on) override
    {
        std::lock_guard<std::mutex> guard(lock);
        if (on == bool(recorder))
            return 0;
        if (on) {
            if (!ready()) {
                errno = EAGAIN;
                return -1;
            }
            if (!card_directory(config.record_root))
                return -1;
            path = media_path(config.record_root, ca_video_recording_extension());
            wait_key = true;
            if (ca_mp4_open(&recorder, path.c_str(), width, height, fps) < 0)
                return -1;
            // The sensor clock runs below the nominal fps; time samples from pts.
            ca_mp4_use_pts_timing(recorder);
            return 0;
        }
        int rc = ca_mp4_close(recorder);
        recorder = nullptr;
        return rc;
    }
    bool recording() const override
    {
        std::lock_guard<std::mutex> guard(lock);
        return recorder;
    }
    const char *recording_path() const override { return path.c_str(); }
    int set_zoom(float ratio) override
    {
        if (!std::isfinite(ratio) || ratio < 1 || ratio > APCAM_ZOOM_MAX) {
            errno = EINVAL;
            return -1;
        }
        // Applied by the stream worker between frames, so this never blocks on a pull.
        want_zoom_step = C11Zoom::from_ratio(ratio).step;
        requested_zoom = ratio;
        return 0;
    }
    float zoom() const override { return C11Zoom{zoom_step.load()}.ratio(); }
    float lens_zoom_command(enum ca_media_lens lens) const override
    {
        return lens == CA_MEDIA_LENS_WIDE ? requested_zoom.load() : NAN;
    }
    float hfov(bool thermal) const override { return thermal ? NAN : ca_lens1_hfov(zoom()); }
    unsigned frame_rate(bool thermal) const override { return thermal ? 0 : fps; }
    int set_lens(enum ca_media_lens l) override { return l == CA_MEDIA_LENS_WIDE ? 0 : unsupported(); }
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
        want_inverted = on;
        return 0;
    }
    int exposure(unsigned, ca_exposure *) override { return -ENODATA; }
    int apply_overlay(const ca_config *) override { return 0; }
    int apply_image(const ca_config *) override { return unsupported(); }

  private:
    // Applies a queued flip; call with pipeline_lock held.
    bool apply_flip()
    {
        const int flip = want_inverted.exchange(-1);
        if (flip < 0 || pipeline.set_inverted(flip))
            return true;
        ca_log("C11 image flip failed");
        healthy = false;
        return false;
    }
    void stream()
    {
        std::vector<uint8_t> frame;
        while (!stopping) {
            uint64_t pts;
            bool key;
            ca_optics optics{};
            while (photo_waiting && !stopping)
                usleep(1000);
            {
                std::lock_guard<std::mutex> guard(pipeline_lock);
                const uint32_t step = want_zoom_step;
                if (step != zoom_step) {
                    // A partial crop/AE update needs a fresh pipeline before further commands.
                    if (!pipeline.set_zoom(C11Zoom{step})) {
                        healthy = false;
                        break;
                    }
                    zoom_step = step;
                }
                if (!apply_flip())
                    break;
                if (!pipeline.video(frame, pts, key)) {
                    healthy = false;
                    break;
                }
                // one pose and field of view for every copy of this frame
                optics = ca_optics_sample(CA_CAL_WIDE, hfov(false), 0);
            }
            ca_live_video_server_publish(live, 0, frame.data(), frame.size(), pts, key, &optics);
            ca_rtsp_push_video_timed(rtsp, 0, frame.data(), frame.size(), key, &optics, pts);
            std::lock_guard<std::mutex> guard(lock);
            if (key)
                wait_key = false;
            if (recorder && !wait_key &&
                ca_mp4_write_video(recorder, frame.data(), frame.size(), pts, key, &optics) < 0) {
                ca_log("C11 recording failed: %s", strerror(errno));
                ca_mp4_close(recorder);
                recorder = nullptr;
            }
        }
    }
    ca_media_config config;
    C11Pipeline pipeline;
    ca_rtsp *rtsp{};
    ca_live_video_server *live{};
    ca_mp4 *recorder{};
    std::atomic<bool> stopping{false}, healthy{false};
    std::atomic<uint32_t> zoom_step{0}, want_zoom_step{0};
    std::atomic<int> want_inverted{-1};
    std::atomic<unsigned> photo_waiting{0};
    std::atomic<float> requested_zoom{1};
    bool wait_key{};
    std::mutex pipeline_lock;
    mutable std::mutex lock;
    std::string path;
    std::thread worker;
};
} // namespace

std::unique_ptr<APC_Media_Backend> APC_Media_Backend::create(const ca_media_config &config)
{
    std::unique_ptr<Media> media(new (std::nothrow) Media(config));
    if (!media || !media->open())
        return {};
    return media;
}
