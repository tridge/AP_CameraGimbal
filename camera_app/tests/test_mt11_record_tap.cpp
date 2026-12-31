#include "../src/backends/mt11/media.cpp"
#include <assert.h>

static bool enabled[2], fail_enable, fail_disable, fail_restore, fail_start;
static td_u32 depth[2];
static unsigned acquired, released, submitted, written;
static td_u32 jpeg_width, jpeg_height;
static std::atomic<uint64_t> generation{1};
static atomic_uint *change;
static bool stale, cancel, during_submit;

static void interrupt_capture()
{
    if (change) ++*change;
    if (cancel) ++generation;
}

td_s32 ss_mpi_vpss_set_grp_crop(ot_vpss_grp, const ot_vpss_crop_info *) { return TD_SUCCESS; }
td_s32 ss_mpi_vpss_start_grp(ot_vpss_grp) { return TD_SUCCESS; }
td_s32 ss_mpi_vpss_stop_grp(ot_vpss_grp) { return TD_SUCCESS; }
td_s32 ss_mpi_sys_get_cur_pts(td_u64 *pts) { *pts = 100; return TD_SUCCESS; }

td_s32 ss_mpi_vpss_get_chn_frame(ot_vpss_grp group, ot_vpss_chn channel,
                                  ot_video_frame_info *frame, td_s32)
{
    assert(group == CA_MT11_WIDE_GROUP && channel == CA_MT11_RECORD_CHN);
    assert(enabled[group] && depth[group] == 1 && acquired == released);
    ++acquired;
    frame->video_frame.pts = acquired == 1 || stale ? 99 : 100;
    if (!during_submit) interrupt_capture();
    return TD_SUCCESS;
}

td_s32 ss_mpi_vpss_release_chn_frame(ot_vpss_grp, ot_vpss_chn, const ot_video_frame_info *)
{
    ++released;
    return TD_SUCCESS;
}

td_s32 ss_mpi_venc_create_chn(ot_venc_chn channel, const ot_venc_chn_attr *attr)
{
    assert(channel == CA_MT11_STILL_VENC && attr->venc_attr.type == OT_PT_JPEG);
    jpeg_width = attr->venc_attr.pic_width;
    jpeg_height = attr->venc_attr.pic_height;
    return TD_SUCCESS;
}

td_s32 ss_mpi_venc_send_frame(ot_venc_chn, const ot_video_frame_info *frame, td_s32)
{
    assert(frame->video_frame.pts == 100);
    ++submitted;
    if (during_submit) interrupt_capture();
    return TD_SUCCESS;
}

td_s32 ss_mpi_venc_query_status(ot_venc_chn, ot_venc_chn_status *status)
{
    status->cur_packs = 1;
    return TD_SUCCESS;
}

td_s32 ss_mpi_venc_get_stream(ot_venc_chn, ot_venc_stream *stream, td_s32)
{
    static td_u8 data[] = {0xff, 0xd8, 0xff, 0xd9};
    stream->pack->addr = data;
    stream->pack->len = sizeof(data);
    return TD_SUCCESS;
}

td_s32 ss_mpi_venc_release_stream(ot_venc_chn, const ot_venc_stream *) { return TD_SUCCESS; }
td_s32 ss_mpi_venc_destroy_chn(ot_venc_chn) { return TD_SUCCESS; }

bool ca_metadata_at(uint64_t, ca_metadata *pose)
{
    pose->have_position = pose->have_vehicle_attitude = pose->have_gimbal_attitude = true;
    pose->alt_amsl_m = 100;
    pose->gimbal_pitch_rad = -M_PI / 2;
    return true;
}

int ca_still_write_jpeg(const char *, char suffix, const unsigned char *, size_t length,
                        const timespec *, char *path, size_t size, const ca_metadata *pose)
{
    assert(suffix == 'C' && length == 4 && pose && pose->hfov_deg > 0);
    snprintf(path, size, "wide.jpg");
    ++written;
    return 0;
}

void ca_log(const char *, ...) {}
td_s32 ss_mpi_venc_start_chn(ot_venc_chn channel, const ot_venc_start_param *)
{
    return fail_start && channel == CA_MT11_THERMAL_RECORD_VENC ? TD_FAILURE : TD_SUCCESS;
}
td_s32 ss_mpi_venc_stop_chn(ot_venc_chn) { return TD_SUCCESS; }
td_s32 ss_mpi_venc_reset_chn(ot_venc_chn) { return TD_SUCCESS; }

td_s32 ss_mpi_vpss_get_chn_attr(ot_vpss_grp group, ot_vpss_chn channel, ot_vpss_chn_attr *attr)
{
    *attr = {};
    if (channel != CA_MT11_RECORD_CHN) return TD_SUCCESS;
    attr->depth = depth[group];
    return TD_SUCCESS;
}

td_s32 ss_mpi_vpss_set_chn_attr(ot_vpss_grp group, ot_vpss_chn channel, const ot_vpss_chn_attr *attr)
{
    if (channel != CA_MT11_RECORD_CHN) return TD_SUCCESS;
    if (group == CA_MT11_WIDE_GROUP && !attr->depth && fail_restore) return TD_FAILURE;
    depth[group] = attr->depth;
    return TD_SUCCESS;
}

td_s32 ss_mpi_vpss_enable_chn(ot_vpss_grp group, ot_vpss_chn channel)
{
    if (channel != CA_MT11_RECORD_CHN) return TD_SUCCESS;
    assert(!enabled[group]);
    if (fail_enable) return TD_FAILURE;
    enabled[group] = true;
    return TD_SUCCESS;
}

td_s32 ss_mpi_vpss_disable_chn(ot_vpss_grp group, ot_vpss_chn channel)
{
    if (channel != CA_MT11_RECORD_CHN) return TD_SUCCESS;
    assert(enabled[group] || group == CA_MT11_ZOOM_GROUP);
    if (fail_disable) return TD_FAILURE;
    enabled[group] = false;
    return TD_SUCCESS;
}

static void test_capture(APC_Media_MT11_State &media)
{
    const auto wide = CA_MT11_WIDE_GROUP, zoom = CA_MT11_ZOOM_GROUP;
    media.selected_group = zoom;
    media.digital_ratio[wide] = 2;
    assert(set_crop_locked(&media, wide, 2) == TD_SUCCESS);
    assert(media.wide_hfov.load() == ca_lens1_hfov(2));

    media.config.settings.main_resolution = CA_VIDEO_720P;
    media.config.settings.recording_resolution = CA_VIDEO_2160P;
    ca_survey_result result{};
    result.request.generation = generation.load();
    result.request.lens = 2;
    assert(capture_wide_survey(&media, result, generation) < 0 && errno == ENOTSUP);
    result.request.lens = 1;
    result.request.aspect = 16.0f / 9;
    result.request.deadline_ms = UINT64_MAX;
    assert(capture_group_jpeg(&media, wide, CA_MT11_RECORD_CHN, 3840, 2160, 'C', &result) < 0);
    assert(errno == EINVAL);
    auto capture = [&](int error) {
        acquired = released = submitted = written = 0;
        result.request.generation = generation.load();
        int rc = capture_wide_survey(&media, result, generation);
        assert(error ? rc < 0 && errno == error : rc == 0);
        assert(acquired == released && !enabled[wide] && !depth[wide]);
        assert(submitted == (!error || during_submit) && written == !error);
    };
    capture(0);
    assert(result.pose.zoom == 2 && result.request.nominal_hfov == ca_lens1_hfov(2));
    assert(acquired == 2 && !strcmp(result.path, "wide.jpg"));
    assert(jpeg_width == 3840 && jpeg_height == 2160);
    media.config.settings.recording_resolution = CA_VIDEO_1080P;
    capture(0);
    assert(jpeg_width == 1920 && jpeg_height == 1080);
    stale = true;
    capture(ETIMEDOUT);
    assert(acquired == 9);
    stale = false;
    change = &media.record_changes;
    capture(ECANCELED);
    change = nullptr;
    cancel = true;
    capture(ECANCELED);
    during_submit = true;
    capture(ECANCELED);
    cancel = false;
    change = &media.record_changes;
    capture(ECANCELED);
}

int main()
{
    APC_Media_MT11_State media{};
    pthread_mutex_init(&media.lock, nullptr);
    pthread_mutex_init(&media.photo_lock, nullptr);
    pthread_mutex_init(&media.venc_lock, nullptr);
    const auto wide = CA_MT11_WIDE_GROUP, zoom = CA_MT11_ZOOM_GROUP;
    media.selected_group = wide;
    media.group_running[wide] = media.group_running[zoom] = true;
    record_tap tap{};
    auto open_tap = [&] {
        tap = {};
        assert(record_tap_open_locked(&media, &tap) == TD_SUCCESS);
        assert(enabled[wide] && depth[wide] == 1);
    };

    open_tap();
    record_tap_close_locked(&media, &tap);
    assert(!enabled[wide] && !depth[wide]);

    // Orientation changes disable the tap before recording takes over.
    open_tap();
    assert(set_inverted_locked(&media, true) == TD_SUCCESS);
    assert(!enabled[wide] && !media.record_tap_enabled);
    assert(set_record_path_locked(&media, true) == TD_SUCCESS);
    record_tap_close_locked(&media, &tap);
    assert(enabled[wide] && !depth[wide]);
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);

    open_tap();
    fail_disable = true;
    record_tap_close_locked(&media, &tap);
    assert(media.record_tap_left_enabled && enabled[wide]);
    fail_disable = false;
    fail_restore = true;
    assert(set_inverted_locked(&media, false) == TD_FAILURE);
    fail_restore = false;
    assert(!enabled[wide] && !media.record_tap_left_enabled);
    assert(set_record_path_locked(&media, true) == TD_SUCCESS && enabled[wide]);
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);

    // Interleave recording transitions while the worker waits for a frame.
    open_tap();
    assert(set_record_path_locked(&media, true) == TD_SUCCESS);
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    record_tap_close_locked(&media, &tap);
    assert(!enabled[wide] && !depth[wide]);

    open_tap();
    unsigned changes = media.record_changes.load();
    assert(set_record_path_locked(&media, true) == TD_SUCCESS);
    assert(media.record_changes.load() != changes);
    record_tap_close_locked(&media, &tap);
    assert(enabled[wide] && !depth[wide]);

    open_tap();
    assert(!media.record_tap_enabled);
    record_tap_close_locked(&media, &tap);
    assert(enabled[wide] && !depth[wide]);

    open_tap();
    changes = media.record_changes.load();
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    assert(media.record_changes.load() != changes);
    record_tap_close_locked(&media, &tap);
    assert(!enabled[wide] && !depth[wide]);

    fail_enable = true;
    tap = {};
    assert(record_tap_open_locked(&media, &tap) == TD_FAILURE);
    record_tap_close_locked(&media, &tap);
    assert(!enabled[wide] && !depth[wide]);
    fail_enable = false;

    // A failed stop must be retried even without a subsequent still.
    assert(set_record_path_locked(&media, true) == TD_SUCCESS);
    fail_disable = true;
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    assert(enabled[wide] && media.record_tap_left_enabled);
    fail_disable = false;
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    assert(!enabled[wide] && !media.record_tap_left_enabled);

    // A failed encoder start must leave the open tap able to clean up.
    open_tap();
    fail_start = true;
    assert(set_record_path_locked(&media, true) == TD_FAILURE);
    assert(enabled[wide] && media.record_tap_enabled && !media.record_path_active);
    fail_start = false;
    record_tap_close_locked(&media, &tap);
    assert(!enabled[wide] && !depth[wide]);

    open_tap();
    fail_start = fail_disable = true;
    assert(set_record_path_locked(&media, true) == TD_FAILURE);
    assert(!media.record_path_active && !media.venc_started[CA_MT11_RGB_RECORD_VENC]);
    fail_start = fail_disable = false;
    record_tap_close_locked(&media, &tap);
    assert(!enabled[wide] && !depth[wide]);

    open_tap();
    fail_disable = fail_start = true;
    record_tap_close_locked(&media, &tap);
    assert(set_record_path_locked(&media, true) == TD_FAILURE);
    assert(enabled[wide] && media.record_tap_left_enabled);
    fail_disable = fail_start = false;
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    assert(!enabled[wide] && !media.record_tap_left_enabled);

    // Recording transitions retry a failed restore without another still.
    open_tap();
    fail_restore = true;
    record_tap_close_locked(&media, &tap);
    fail_restore = false;
    assert(set_record_path_locked(&media, true) == TD_SUCCESS);
    assert(enabled[wide] && !depth[wide] && !media.record_depth_stuck);
    open_tap();
    fail_restore = true;
    record_tap_close_locked(&media, &tap);
    fail_restore = false;
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    assert(!enabled[wide] && !depth[wide] && !media.record_depth_stuck);

    open_tap();
    fail_disable = fail_restore = true;
    record_tap_close_locked(&media, &tap);
    assert(enabled[wide] && depth[wide] == 1);
    assert(media.record_tap_left_enabled && media.record_depth_stuck);
    fail_disable = fail_restore = false;
    open_tap();
    assert(!media.record_tap_left_enabled);
    assert(set_record_path_locked(&media, true) == TD_SUCCESS && depth[wide] == 1);
    record_tap_close_locked(&media, &tap);
    assert(enabled[wide] && !depth[wide] && !media.record_depth_stuck);
    assert(set_record_path_locked(&media, false) == TD_SUCCESS && !enabled[wide]);
    media.selected_group = zoom;
    changes = media.record_changes.load();
    assert(set_record_path_locked(&media, true) == TD_SUCCESS);
    open_tap();
    record_tap_close_locked(&media, &tap);
    assert(enabled[zoom] && !enabled[wide] && !depth[wide]);
    assert(set_record_path_locked(&media, false) == TD_SUCCESS);
    assert(media.record_changes.load() == changes);
    test_capture(media);
    pthread_mutex_destroy(&media.photo_lock);
    pthread_mutex_destroy(&media.lock);
    pthread_mutex_destroy(&media.venc_lock);
    puts("PASS MT11 survey record channel transitions, capture and cleanup");
}
