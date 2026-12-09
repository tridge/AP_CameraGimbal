#pragma once
// Pyramidal KLT optical flow matching OpenCV's goodFeaturesToTrack() and
// calcOpticalFlowPyrLK(). Memory is allocated by init() only.
#include <cstdint>
#include <memory>

namespace opticalflow {

struct KLTParams {
    float scale = .5f;           // frames are averaged down by this (.5 or 1)
    int max_corners = 50;
    float corner_quality = .2f;  // fraction of the strongest corner
    float corner_distance = 10;  // pixels, after scaling
    int corner_block = 5;
    int window = 15;             // LK window, pixels
    int levels = 2;              // pyramid levels above the base
    int iterations = 20;
    float epsilon = .03f;        // pixels; stop when a step is smaller
    // Fewer tracked than this retries with a smaller window and pyramid.
    int min_tracked = 5;
    int retry_window = 12, retry_levels = 1, retry_iterations = 30;
    float retry_epsilon = .01f;
};

enum class KLTStatus : uint8_t {
    OK = 0,
    NO_PREVIOUS,  // the first frame, or one of a different size
    NO_CORNERS,
    NOT_TRACKED,
    ERROR,        // not initialised, or a frame too small or larger than init() allowed
};

struct KLTResult {
    KLTStatus status = KLTStatus::ERROR;
    float flow_x = 0, flow_y = 0;  // input pixels, x right and y down
    uint16_t corners = 0, tracked = 0;
};

class KLTTracker {
public:
    KLTTracker();
    ~KLTTracker();
    KLTTracker(const KLTTracker &) = delete;
    KLTTracker &operator=(const KLTTracker &) = delete;

    // Allocates for frames up to max_width x max_height; false if out of memory,
    // the parameters are unusable or the frames would be too small.
    bool init(unsigned max_width, unsigned max_height, const KLTParams &params = KLTParams());
    // The next frame starts again.
    void reset();
    // 8-bit luma; stride is the distance between rows in bytes. Every outcome
    // keeps this frame as the previous one.
    KLTResult update(const uint8_t *pixels, unsigned width, unsigned height, unsigned stride);

private:
    struct State;
    std::unique_ptr<State> _state;
};

}  // namespace opticalflow
