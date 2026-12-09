#include "camera_app/APC_OpticalFlow.h"
#include "camera_app/APC_Media_Backend.h"
#include "camera_app/backend.h"
#include "camera_app/binlog.h"
#include <cmath>
#include <climits>
#include <cstring>
#include <new>
#include <time.h>
#include <unistd.h>

static constexpr uint64_t ATTITUDE_TIMEOUT_MS = 1000;
static constexpr uint64_t NO_FRAMES_MS = 1000;
static constexpr unsigned FRAME_TIMEOUT_MS = 200;
static constexpr unsigned DISABLED_WAIT_MS = 1000;
static constexpr unsigned LUMA_POLL_MS = 5;
static_assert(sizeof(ca_tracking_frame::pixels) <= sizeof(ca_flow_frame::pixels), "tracking luma fits");

static uint64_t monotonic_us()
{
    timespec t {}; clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000 + t.tv_nsec / 1000;
}

// APC_Condition waits until a CLOCK_REALTIME deadline.
static timespec realtime_after_ms(unsigned ms)
{
    timespec until {}; clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += long(ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    return until;
}

static int16_t truncate_px(float px)
{
    if (!(px > SHRT_MIN)) return SHRT_MIN;
    return px < SHRT_MAX ? int16_t(px) : SHRT_MAX;
}

bool APC_OpticalFlow::open(APC_Media_Backend *media)
{
    close();
    if (!media || _lock.error() || _wake.error()) return false;
    const bool own_frames = media->flow_available();
    _engine = ca_flow_engine_create();
    _frame = new (std::nothrow) ca_flow_frame;
    if (!own_frames) _luma = new (std::nothrow) ca_tracking_frame;
    if (!_engine || !_frame || (!own_frames && !_luma)) { close(); return false; }
    _media = media; _hfov_deg = 0; _zoomed = false; _waited = false; _quit = false;
    const int error = pthread_create(&_thread, nullptr, [](void *p) -> void * {
        static_cast<APC_OpticalFlow *>(p)->run(); return nullptr;
    }, this);
    if (error) { close(); return false; }
    _running = true;
    return true;
}

void APC_OpticalFlow::close()
{
    if (_running) {
        { APC_LockGuard guard(_lock); _quit = true; _wake.signal(); }
        pthread_join(_thread, nullptr); _running = false;
    }
    ca_flow_engine_destroy(_engine); _engine = nullptr;
    delete _frame; _frame = nullptr;
    delete _luma; _luma = nullptr;
    _media = nullptr;
    _state = CA_FLOW_STATE_OFF;
    APC_LockGuard guard(_lock);
    _queue_count = 0;
}

void APC_OpticalFlow::configure(const ca_optical_flow_config &config)
{
    APC_LockGuard guard(_lock);
    if (config.enabled == _config.enabled && config.max_tilt_deg == _config.max_tilt_deg &&
        config.gimbal_check == _config.gimbal_check) return;
    _config = config; ++_generation; _queue_count = 0; _wake.signal();
}

void APC_OpticalFlow::update(ca_backend *gimbal, float hfov_deg, bool zoomed)
{
    _hfov_deg = hfov_deg;
    ca_gimbal_attitude attitude {};
    const bool have = gimbal && ca_backend_gimbal_attitude(gimbal, &attitude) && std::isfinite(attitude.pitch_rad);
    APC_LockGuard guard(_lock);
    if (zoomed != _zoomed) { _zoomed = zoomed; _wake.signal(); }
    if (!have) return;
    _have_attitude = true; _pitch_rad = attitude.pitch_rad; _yaw_rad = attitude.yaw_rad;
    _attitude_ms = attitude.timestamp_ms;
}

void APC_OpticalFlow::pop_front()
{
    _queue_head = (_queue_head + 1) % QUEUE; _queue_count--;
}

bool APC_OpticalFlow::poll(ca_flow_sample &sample)
{
    APC_LockGuard guard(_lock);
    if (!_queue_count) return false;
    const uint64_t oldest_us = monotonic_us() - CA_FLOW_MAX_AGE_MS * 1000;
    while (_queue_count && _queued_us[_queue_head] < oldest_us) pop_front();
    if (!_queue_count) return false;
    sample = _queue[_queue_head];
    pop_front();
    return true;
}

void APC_OpticalFlow::publish(const ca_flow_sample &sample, unsigned generation, uint64_t now_us)
{
    APC_LockGuard guard(_lock);
    if (generation != _generation) return;
    if (_queue_count == QUEUE) pop_front();
    const unsigned i = (_queue_head + _queue_count++) % QUEUE;
    _queue[i] = sample;
    _queued_us[i] = now_us;
}

// With the gimbal check, the camera faces down only with a fresh attitude
// within the tilt limit. Otherwise flow is still sent with quality 0: the
// flight controller keeps the sensor healthy but does not fuse it.
bool APC_OpticalFlow::facing_down(const ca_optical_flow_config &config, float &tilt_rad, float &yaw_rad)
{
    tilt_rad = NAN; yaw_rad = 0;
    if (!config.gimbal_check) return true;
    APC_LockGuard guard(_lock);
    const uint64_t now_ms = monotonic_us() / 1000;
    if (!_have_attitude || now_ms > _attitude_ms + ATTITUDE_TIMEOUT_MS) return false;
    tilt_rad = ca_flow_tilt_rad(_pitch_rad);
    yaw_rad = _yaw_rad;
    return tilt_rad <= config.max_tilt_deg * .01745329252f;
}

// Waits for a tracking luma; it has no flow crop. One that was already
// waiting is dropped: some cameras only time a frame when it is read.
bool APC_OpticalFlow::wait_luma()
{
    const uint64_t deadline = monotonic_us() + FRAME_TIMEOUT_MS * 1000;
    while (!_zoomed && monotonic_us() < deadline) {
        if (!_media->tracking_frame(*_luma) || _luma->timestamp_ms * 1000 == _frame->timestamp_us) {
            _waited = true;
        } else {
            _frame->timestamp_us = _luma->timestamp_ms * 1000;
            if (_waited) {
                _waited = false;
                _frame->width = _frame->source_width = _luma->width;
                _frame->height = _frame->source_height = _luma->height;
                memcpy(_frame->pixels, _luma->pixels, size_t(_luma->width) * _luma->height);
                return true;
            }
        }
        usleep(LUMA_POLL_MS * 1000);
    }
    return false;
}

void APC_OpticalFlow::run()
{
    unsigned generation = ~0U;
    uint64_t last_frame_us = monotonic_us();
    for (;;) {
        _lock.lock();
        if (_quit) { _lock.unlock(); return; }
        const ca_optical_flow_config config = _config;
        const unsigned current = _generation;
        if (current != generation) {
            generation = current;
            ca_flow_engine_reset(_engine);
            last_frame_us = monotonic_us();
        }
        if (!config.enabled) {
            _state = CA_FLOW_STATE_OFF;
            _waited = false;
            _wake.wait_until(_lock, realtime_after_ms(DISABLED_WAIT_MS));
            _lock.unlock();
            continue;
        }
        // The tracking luma follows the zoom: it measures only at 1x. Quality 0
        // keeps the flight controller's sensor healthy meanwhile.
        if (_luma && _zoomed) {
            _state = CA_FLOW_STATE_NO_FRAMES;
            _waited = false;
            _wake.wait_until(_lock, realtime_after_ms(FRAME_TIMEOUT_MS));
            _lock.unlock();
            ca_flow_sample idle;
            idle.timestamp_us = monotonic_us();
            publish(idle, generation, idle.timestamp_us);
            continue;
        }
        _lock.unlock();
        const bool got = _luma ? wait_luma() : _media->flow_frame(*_frame, FRAME_TIMEOUT_MS);
        const float hfov_deg = _hfov_deg;
        if (!got || !ca_flow_hfov_valid(hfov_deg)) {
            if (monotonic_us() > last_frame_us + NO_FRAMES_MS * 1000) {
                ca_flow_engine_reset(_engine);
                _state = CA_FLOW_STATE_NO_FRAMES;
            }
            continue;
        }
        const uint64_t began = monotonic_us();
        last_frame_us = began;
        const ca_flow_result r = ca_flow_engine_update(_engine, *_frame);
        const uint64_t processed = monotonic_us();
        float tilt_rad, yaw_rad;
        const bool down = facing_down(config, tilt_rad, yaw_rad);
        float flow_x = r.flow_x_px, flow_y = r.flow_y_px;
        ca_flow_unyaw(flow_x, flow_y, yaw_rad);
        const float focal_px = ca_flow_focal_px(_frame->source_width, hfov_deg);
        ca_flow_sample sample;
        const bool valid = r.status == CA_FLOW_OK && r.dt_s > 0 && r.dt_s <= CA_FLOW_MAX_DT_S && focal_px > 0;
        if (valid) {
            sample.timestamp_us = _frame->timestamp_us;
            sample.flow_x = truncate_px(flow_x); sample.flow_y = truncate_px(flow_y);
            sample.rate_x = ca_flow_rate(flow_x, focal_px, r.dt_s);
            sample.rate_y = ca_flow_rate(flow_y, focal_px, r.dt_s);
            sample.quality = down && r.tracked >= CA_FLOW_MIN_TRACKED ? 255 : 0;
            publish(sample, generation, processed);
        }
        _state = down ? CA_FLOW_STATE_RUNNING : CA_FLOW_STATE_NOT_DOWN;
        constexpr float deg = 57.295779513f;
        CA_BINLOG(CA_LOG_FLOW, ca_log_flow, .frame_us = _frame->timestamp_us,
            .result = uint8_t(r.status), .sent = uint8_t(valid),
            .flow_x = flow_x, .flow_y = flow_y, .rate_x = sample.rate_x, .rate_y = sample.rate_y,
            .dt = r.dt_s, .tilt = tilt_rad * deg, .corners = r.corners, .tracked = r.tracked,
            .process_ms = (processed - began) * .001f);
    }
}
