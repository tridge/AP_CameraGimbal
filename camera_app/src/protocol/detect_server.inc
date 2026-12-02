// Thermal detection: geolocate scan results, track objects and report them in DATA96.
#if APCAM_HAVE_RAW_THERMAL
struct detect_runtime {
    ca_detection_tracker tracker;
    ca_detect_config applied{};
    bool configured=false, failed=false;
    uint64_t stats_ms=0, retry_ms=0;
    uint32_t no_pose=0, no_terrain=0, stale=0, sent=0, stats=0;
};

static bool same_detect_config(const ca_detect_config &a, const ca_detect_config &b)
{
    return a.enable==b.enable && a.gap==b.gap && a.allow==b.allow && a.rate_hz==b.rate_hz &&
        a.confirm_ms==b.confirm_ms && a.lost_ms==b.lost_ms && a.radius_m==b.radius_m && a.log==b.log;
}

// Autopilot terrain height, accepted under the survey rules for this pose.
static bool detect_terrain_plane(struct ca_mavlink_server *s, uint64_t now, const ca_metadata &pose, float &plane)
{
    const auto &v=*s->survey;
    const auto &cfg=s->settings.survey;
    plane=v.terrain.terrain_height;
    double distance=hypot((pose.lat_e7-double(v.terrain.lat))*1e-7*111319.5,
        remainder((pose.lon_e7-double(v.terrain.lon))*1e-7,360.0)*111319.5*cos(pose.lat_e7*1e-7*PI_F/180));
    return v.terrain_ms && now-v.terrain_ms<=cfg.terrain_ms && v.terrain.spacing && isfinite(plane) &&
        isfinite(v.terrain.current_height) && pose.alt_amsl_m-plane>5 &&
        fabs((pose.alt_amsl_m-plane)-v.terrain.current_height)<=cfg.terrain_tol && distance<=cfg.terrain_m;
}

static void detect_scan(struct ca_mavlink_server *s, uint64_t now, const ca_scan_sample &sample)
{
    auto &d=*s->detect;
    const auto &r=sample.scan;
    const auto &c=sample.context;
    // work queued across a stall or a media reopen no longer describes the scene
    if(now>sample.mono_us/1000+2000) { d.stale++; return; }
    const float peak=r.window_count?r.peak/64.0f-273.15f:NAN, gap=r.gap_bins*0.25f;
    uint8_t flags=(r.bad?1:0)|(r.split?2:0)|(r.detected?4:0);
    uint8_t status=255; // no detection: positioning not attempted
    if(r.detected) {
        ca_detection found{};
        status=CA_PROJECT_NO_POSE;
        if(c.have_pose) {
            // a replayed frame's ground height is a fallback, or the answer when fixed
            ca_project_ground ground{c.have_ground&&c.ground_fixed?nullptr:ca_terrain_height,c.have_ground,c.ground_m};
            if(!ground.have_plane) ground.have_plane=detect_terrain_plane(s,now,c.pose,ground.plane);
            status=ca_project_pixel(c.pose,c.hfov_deg,CA_DETECT_WIDTH,CA_DETECT_HEIGHT,r.x,r.y,c.rotated_180,
                ground,found.lat_e7,found.lon_e7,found.alt_m);
        }
        if(status==CA_PROJECT_OK) {
            flags|=8;
            found.image_ms=sample.mono_us/1000;
            // a clock that was never set is not UTC
            found.utc_us=sample.utc_us>UINT64_C(1500000000000000)?sample.utc_us:0;
            found.peak_c=peak; found.gap_c=gap; found.hot_count=r.hot_count; found.x=r.x; found.y=r.y;
            d.tracker.add(found);
        } else if(status==CA_PROJECT_NO_POSE || status==CA_PROJECT_NO_GEOMETRY) d.no_pose++;
        else d.no_terrain++;
    }
    if(!sample.log_otsu) return;
    CA_BINLOG(CA_LOG_TDET,ca_log_tdet,.frame_us=sample.mono_us,.flags=flags,.position=status,
        .gap=uint16_t(r.gap_bins),.hot=r.hot_count,.threshold=r.split?r.threshold/64.0f-273.15f:NAN,.mask=r.mask_count,
        .window=r.window_count,.x=r.x,.y=r.y,.peak=peak,.scan_us=uint32_t(sample.scan_us));
    if(!r.bad) CA_BINLOG(CA_LOG_TDOT,ca_log_tdot,.frame_us=sample.mono_us,.dc=r.otsu_dc,.sep=r.otsu_sep,
        .count=r.otsu_count,.window=r.otsu_window);
}

static void detect_send(struct ca_mavlink_server *s, const ca_detection_report &r)
{
    mavlink_data96_t packet{};
    packet.type=CA_DETECTION_DATA96_TYPE;
    packet.len=CA_DETECTION_DATA96_LEN;
    // image time on the same clock as boot_ms()
    ca_detection_encode(r,r.last.image_ms>s->started_ms?uint32_t(r.last.image_ms-s->started_ms):0,packet.data);
    mavlink_message_t message;
    (void)mavlink_msg_data96_encode_status(s->system_id,s->camera_component_id,&s->encode_status,&message,&packet);
    broadcast_message(s,&message);
    s->detect->sent++;
    ca_thermal_stream_detection({r.id,r.flags,r.last.lat_e7,r.last.lon_e7,r.last.alt_m,r.last.peak_c,r.last.gap_c,
        r.last.x,r.last.y,r.last.utc_us,r.last.image_ms});
    CA_BINLOG(CA_LOG_TDOB,ca_log_tdob,.id=r.id,.flags=r.flags,.lat=r.last.lat_e7,.lon=r.last.lon_e7,
        .alt=r.last.alt_m,.peak=r.last.peak_c,.gap=r.last.gap_c,.hot=r.last.hot_count,.x=r.last.x,.y=r.last.y,
        .image_ms=r.last.image_ms);
}

static void detect_log_config(const ca_detect_config &cfg)
{
    CA_BINLOG(CA_LOG_TDCF,ca_log_tdcf,.enable=cfg.enable,.gap=uint16_t(cfg.gap),.allow=uint8_t(cfg.allow),
            .rate=uint8_t(cfg.rate_hz),.confirm=uint16_t(cfg.confirm_ms),.lost=uint16_t(cfg.lost_ms),
            .radius=uint16_t(cfg.radius_m),.log=cfg.log);
}

static void update_detection(struct ca_mavlink_server *s, uint64_t now)
{
    auto &d=*s->detect;
    const auto &cfg=s->settings.detect;
    // settings that could not be applied are tried again every few seconds, not every loop
    if(d.configured ? !same_detect_config(cfg,d.applied) : now-d.retry_ms>=5000 || !d.retry_ms) {
        d.retry_ms=now;
        // What was scanned under the old settings is counted first, then what is still in view
        // is judged at this tick.
        ca_scan_sample scanned;
        while(ca_detector_poll(scanned)) detect_scan(s,now,scanned);
        if(now>250) d.tracker.tick(now-250);
        if(d.applied.enable && !cfg.enable) d.tracker.clear();
        ca_tracker_config t;
        // Both windows must span more than one scan, or a steady source could never be confirmed
        // and would be lost between scans.
        const unsigned scan_ms=1000/cfg.rate_hz;
        t.confirm_ms=cfg.confirm_ms?std::max(cfg.confirm_ms,scan_ms*3/2):0;
        t.lost_ms=std::max(cfg.lost_ms,2*scan_ms); t.radius_m=cfg.radius_m;
        d.tracker.configure(t);
        const bool applied=ca_detector_configure(cfg);
        // without a detector the settings are tried again, and a reader of the log is told once
        if(!applied && cfg.enable && !d.failed) {
            ca_log("thermal detection is enabled but the detector is not available");
            // the parameter was accepted before this was known
            parameter_status(s,"Thermal detection unavailable");
        }
        d.failed=!applied;
        d.applied=cfg; d.configured=applied;
        if(applied) detect_log_config(cfg);
    }
    ca_scan_sample sample;
    while(ca_detector_poll(sample)) detect_scan(s,now,sample);
    // behind the clock by more than a scan takes, so a frame from before an object's lost time
    // that is still being scanned is counted before the object is given up
    if(now>250) d.tracker.tick(now-250);
    ca_detection_report report;
    // bound the burst on the link
    for(unsigned i=0;i<4 && d.tracker.next(now,report);i++) detect_send(s,report);
    if(cfg.enable && now-d.stats_ms>=1000) {
        d.stats_ms=now;
        // again every ten seconds, so a log that starts later still says what the settings were
        if(d.stats++%10==0) detect_log_config(cfg);
        const auto n=ca_detector_counters();
        CA_BINLOG(CA_LOG_TDST,ca_log_tdst,.accepted=n.accepted,.busy=n.busy_drops,.rate=n.rate_drops,
            .completed=n.completed,.bad=n.bad_frames,.result_drops=n.result_drops+d.stale,.no_pose=d.no_pose,
            .no_terrain=d.no_terrain,.sent=d.sent,.objects=uint16_t(d.tracker.active()),
            .lost_drops=d.tracker.dropped());
    }
}
#endif
