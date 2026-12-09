// Each step follows the OpenCV 4 function named in its comment.
#include "opticalflow/klt.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <new>

namespace opticalflow {
namespace {

constexpr int MAX_LEVELS = 4;
constexpr int MAX_BLOCK = 31;

template <typename T>
std::unique_ptr<T[]> allocate(size_t count)
{
    return std::unique_ptr<T[]>(new (std::nothrow) T[count]);
}

// BORDER_REFLECT_101 for an offset of less than one image width past an edge.
inline int reflect(int i, int size)
{
    if (size == 1) return 0;
    if (i < 0) return -i;
    if (i >= size) return 2 * size - 2 - i;
    return i;
}

struct Plane {
    std::unique_ptr<uint8_t[]> pixels;
    int width = 0, height = 0;
    uint8_t at(int x, int y) const { return pixels[reflect(y, height) * width + reflect(x, width)]; }
};

// Scharr x and y derivatives, interleaved, as calcScharrDeriv() makes them.
struct Gradient {
    std::unique_ptr<int16_t[]> d;
    int width = 0, height = 0;
};

struct Pyramid {
    Plane level[MAX_LEVELS + 1];
    int count = 0;  // levels above the base
};

struct Corner {
    float value;
    int index;
};

}  // namespace

struct KLTTracker::State {
    KLTParams params;
    int input_width = 0, input_height = 0;
    Pyramid pyramids[2];
    Pyramid *previous = &pyramids[0], *current = &pyramids[1];
    bool have_previous = false;
    Gradient gradient[MAX_LEVELS + 1];
    // Corner search
    std::unique_ptr<float[]> cov, rows, eig;
    std::unique_ptr<Corner[]> candidates;
    std::unique_ptr<int[]> grid_cells, grid_next;
    // Tracking, one entry per corner
    std::unique_ptr<float[]> corners, tracked, error;
    std::unique_ptr<uint8_t[]> status;
    std::unique_ptr<float[]> window;  // I, dIx, dIy for one corner
    std::unique_ptr<int[]> pyramid_rows;  // horizontally filtered rows of one level

    bool allocate_all(int width, int height);
    void downscale(const uint8_t *pixels, int width, int height, int stride);
    void build_pyramid(Pyramid &pyramid);
    bool large_enough(int width, int height) const;
    void scharr(const Plane &plane, Gradient &out);
    int find_corners();
    int track(int count, int window, int levels, int iterations, float epsilon);
};

namespace {

// Level sizes as pyrDown() makes them.
inline int half(int size) { return (size + 1) / 2; }

// Input size after resize(..., scale, scale).
inline int scaled(int size, float scale) { return scale == 1 ? size : int(std::lrint(size * .5)); }

}  // namespace

// The base level must be larger than the windows, as every level above it is.
bool KLTTracker::State::large_enough(int width, int height) const
{
    const int need = std::max({params.window, params.retry_window, params.corner_block});
    return scaled(width, params.scale) > need && scaled(height, params.scale) > need;
}

bool KLTTracker::State::allocate_all(int width, int height)
{
    const size_t pixels = size_t(width) * height;
    for (Pyramid &pyramid : pyramids) {
        int w = width, h = height;
        for (int i = 0; i <= MAX_LEVELS; i++) {
            pyramid.level[i].pixels = allocate<uint8_t>(size_t(w) * h);
            if (!pyramid.level[i].pixels) return false;
            w = half(w);
            h = half(h);
        }
    }
    int w = width, h = height;
    for (Gradient &g : gradient) {
        g.d = allocate<int16_t>(size_t(w) * h * 2);
        if (!g.d) return false;
        w = half(w);
        h = half(h);
    }
    const int cell = int(std::lrint(params.corner_distance));
    const size_t cells = size_t((width + cell - 1) / cell) * ((height + cell - 1) / cell);
    const size_t n = size_t(params.max_corners);
    const int window_max = std::max(params.window, params.retry_window);
    cov = allocate<float>(pixels * 3);
    rows = allocate<float>(pixels * 3);
    eig = allocate<float>(pixels);
    candidates = allocate<Corner>(pixels);
    grid_cells = allocate<int>(cells);
    grid_next = allocate<int>(n);
    corners = allocate<float>(n * 2);
    tracked = allocate<float>(n * 2);
    error = allocate<float>(n);
    status = allocate<uint8_t>(n);
    window = allocate<float>(size_t(window_max) * window_max * 3);
    pyramid_rows = allocate<int>(size_t(height) * half(width));
    return cov && rows && eig && candidates && grid_cells && grid_next && corners && tracked && error &&
           status && window && pyramid_rows;
}

// resize(..., .5, .5, INTER_LINEAR) is a rounded 2x2 mean (resizeAreaFast).
void KLTTracker::State::downscale(const uint8_t *pixels, int width, int height, int stride)
{
    Plane &out = current->level[0];
    if (params.scale == 1) {
        out.width = width;
        out.height = height;
        for (int y = 0; y < height; y++) memcpy(&out.pixels[size_t(y) * width], pixels + size_t(y) * stride, width);
        return;
    }
    out.width = scaled(width, params.scale);
    out.height = scaled(height, params.scale);
    for (int y = 0; y < out.height; y++) {
        const uint8_t *r0 = pixels + size_t(std::min(2 * y, height - 1)) * stride;
        const uint8_t *r1 = pixels + size_t(std::min(2 * y + 1, height - 1)) * stride;
        uint8_t *d = &out.pixels[size_t(y) * out.width];
        for (int x = 0; x < out.width; x++) {
            const int x0 = std::min(2 * x, width - 1), x1 = std::min(2 * x + 1, width - 1);
            d[x] = uint8_t((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 2) >> 2);
        }
    }
}

// buildOpticalFlowPyramid(): pyrDown() with a [1 4 6 4 1] kernel, stopping
// before a level no larger than the window.
void KLTTracker::State::build_pyramid(Pyramid &pyramid)
{
    pyramid.count = 0;
    const int window = params.window;
    const int levels = std::max(params.levels, params.retry_levels);
    for (int i = 0; i < levels; i++) {
        const Plane &src = pyramid.level[i];
        Plane &dst = pyramid.level[i + 1];
        dst.width = half(src.width);
        dst.height = half(src.height);
        if (dst.width <= window || dst.height <= window) break;
        // Separable: every source row filtered across, then down.
        for (int y = 0; y < src.height; y++) {
            const uint8_t *s = &src.pixels[size_t(y) * src.width];
            int *r = &pyramid_rows[size_t(y) * dst.width];
            for (int x = 0; x < dst.width; x++) {
                const int c = 2 * x;
                if (c >= 2 && c + 2 < src.width)
                    r[x] = s[c - 2] + 4 * s[c - 1] + 6 * s[c] + 4 * s[c + 1] + s[c + 2];
                else
                    r[x] = s[reflect(c - 2, src.width)] + 4 * s[reflect(c - 1, src.width)] + 6 * s[c] +
                           4 * s[reflect(c + 1, src.width)] + s[reflect(c + 2, src.width)];
            }
        }
        for (int y = 0; y < dst.height; y++) {
            const int c = 2 * y, h = src.height;
            const int *r0 = &pyramid_rows[size_t(reflect(c - 2, h)) * dst.width];
            const int *r1 = &pyramid_rows[size_t(reflect(c - 1, h)) * dst.width];
            const int *r2 = &pyramid_rows[size_t(c) * dst.width];
            const int *r3 = &pyramid_rows[size_t(reflect(c + 1, h)) * dst.width];
            const int *r4 = &pyramid_rows[size_t(reflect(c + 2, h)) * dst.width];
            uint8_t *d = &dst.pixels[size_t(y) * dst.width];
            for (int x = 0; x < dst.width; x++)
                d[x] = uint8_t((r0[x] + 4 * r1[x] + 6 * r2[x] + 4 * r3[x] + r4[x] + 128) >> 8);
        }
        pyramid.count = i + 1;
    }
}

// calcScharrDeriv(): [3 10 3] smoothing across, [-1 0 1] along, reflected
// edges. Values are 32 times the intensity gradient.
void KLTTracker::State::scharr(const Plane &plane, Gradient &out)
{
    const int w = plane.width, h = plane.height;
    out.width = w;
    out.height = h;
    for (int y = 0; y < h; y++) {
        const uint8_t *s0 = &plane.pixels[size_t(reflect(y - 1, h)) * w];
        const uint8_t *s1 = &plane.pixels[size_t(y) * w];
        const uint8_t *s2 = &plane.pixels[size_t(reflect(y + 1, h)) * w];
        int16_t *d = &out.d[size_t(y) * w * 2];
        auto smooth = [&](int x) { return 3 * (s0[x] + s2[x]) + 10 * s1[x]; };
        auto diff = [&](int x) { return s2[x] - s0[x]; };
        for (int x = 0; x < w; x++) {
            const int l = reflect(x - 1, w), r = reflect(x + 1, w);
            d[2 * x] = int16_t(smooth(r) - smooth(l));
            d[2 * x + 1] = int16_t(3 * (diff(r) + diff(l)) + 10 * diff(x));
        }
    }
}

// goodFeaturesToTrack() with cornerMinEigenVal() (no Harris).
int KLTTracker::State::find_corners()
{
    const Plane &p = previous->level[0];
    const int w = p.width, h = p.height, b = params.corner_block / 2;
    const float scale = 1.f / (4 * params.corner_block * 255);
    for (int y = 0; y < h; y++) {
        const uint8_t *u = &p.pixels[size_t(reflect(y - 1, h)) * w];
        const uint8_t *m = &p.pixels[size_t(y) * w];
        const uint8_t *d = &p.pixels[size_t(reflect(y + 1, h)) * w];
        for (int x = 0; x < w; x++) {
            const int l = x ? x - 1 : 1, r = x + 1 < w ? x + 1 : w - 2;
            const float dx = scale * ((u[r] + 2 * m[r] + d[r]) - (u[l] + 2 * m[l] + d[l]));
            const float dy = scale * ((d[l] + 2 * d[x] + d[r]) - (u[l] + 2 * u[x] + u[r]));
            float *c = &cov[(size_t(y) * w + x) * 3];
            c[0] = dx * dx;
            c[1] = dx * dy;
            c[2] = dy * dy;
        }
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float *s = &rows[(size_t(y) * w + x) * 3];
            s[0] = s[1] = s[2] = 0;
            const bool inside = x >= b && x + b < w;
            for (int k = -b; k <= b; k++) {
                const float *c = &cov[(size_t(y) * w + (inside ? x + k : reflect(x + k, w))) * 3];
                s[0] += c[0];
                s[1] += c[1];
                s[2] += c[2];
            }
        }
    }
    float best = 0;
    for (int y = 0; y < h; y++) {
        const float *row[MAX_BLOCK];
        for (int k = -b; k <= b; k++) row[k + b] = &rows[size_t(reflect(y + k, h)) * w * 3];
        for (int x = 0; x < w; x++) {
            float s[3] = {0, 0, 0};
            for (int k = 0; k < params.corner_block; k++) {
                const float *r = row[k] + size_t(x) * 3;
                s[0] += r[0];
                s[1] += r[1];
                s[2] += r[2];
            }
            const float a = s[0] * .5f, c = s[2] * .5f;
            const float v = (a + c) - std::sqrt((a - c) * (a - c) + s[1] * s[1]);
            eig[size_t(y) * w + x] = v;
            best = std::max(best, v);
        }
    }
    const float threshold = best * params.corner_quality;
    int count = 0;
    for (int y = 1; y < h - 1; y++) {
        for (int x = 1; x < w - 1; x++) {
            const float *e = &eig[size_t(y) * w + x];
            const float v = *e;
            if (!(v > threshold)) continue;
            if (v < e[-w - 1] || v < e[-w] || v < e[-w + 1] || v < e[-1] || v < e[1] || v < e[w - 1] ||
                v < e[w] || v < e[w + 1])
                continue;
            candidates[count++] = {v, y * w + x};
        }
    }
    // OpenCV breaks ties towards the later pixel.
    std::sort(&candidates[0], &candidates[count], [](const Corner &l, const Corner &r) {
        return l.value != r.value ? l.value > r.value : l.index > r.index;
    });
    const float distance = params.corner_distance;
    int accepted = 0;
    const int cell = int(std::lrint(distance));
    const int grid_w = (w + cell - 1) / cell, grid_h = (h + cell - 1) / cell;
    std::fill(&grid_cells[0], &grid_cells[size_t(grid_w) * grid_h], -1);
    for (int i = 0; i < count && accepted < params.max_corners; i++) {
        const int x = candidates[i].index % w, y = candidates[i].index / w;
        const int cx = x / cell, cy = y / cell;
        bool good = true;
        for (int gy = std::max(0, cy - 1); good && gy <= std::min(grid_h - 1, cy + 1); gy++) {
            for (int gx = std::max(0, cx - 1); good && gx <= std::min(grid_w - 1, cx + 1); gx++) {
                for (int m = grid_cells[gy * grid_w + gx]; m >= 0; m = grid_next[m]) {
                    const float dx = x - corners[2 * m], dy = y - corners[2 * m + 1];
                    if (dx * dx + dy * dy < distance * distance) {
                        good = false;
                        break;
                    }
                }
            }
        }
        if (!good) continue;
        corners[2 * accepted] = float(x);
        corners[2 * accepted + 1] = float(y);
        grid_next[accepted] = grid_cells[cy * grid_w + cx];
        grid_cells[cy * grid_w + cx] = accepted;
        accepted++;
    }
    return accepted;
}

namespace {

// Bilinear sample: images reflect at the edges, gradients are zero beyond them
// (the borders calcOpticalFlowPyrLK() pads with).
struct Bilinear {
    int x, y;
    float w00, w01, w10, w11;
    Bilinear(float fx, float fy)
        : x(int(std::floor(fx))), y(int(std::floor(fy)))
    {
        const float a = fx - x, b = fy - y;
        w00 = (1 - a) * (1 - b);
        w01 = a * (1 - b);
        w10 = (1 - a) * b;
        w11 = a * b;
    }
    float image(const Plane &p, int dx, int dy) const
    {
        const int x0 = x + dx, y0 = y + dy;
        if (x0 >= 0 && y0 >= 0 && x0 + 1 < p.width && y0 + 1 < p.height) {
            const uint8_t *s = &p.pixels[size_t(y0) * p.width + x0];
            return w00 * s[0] + w01 * s[1] + w10 * s[p.width] + w11 * s[p.width + 1];
        }
        return w00 * p.at(x0, y0) + w01 * p.at(x0 + 1, y0) + w10 * p.at(x0, y0 + 1) + w11 * p.at(x0 + 1, y0 + 1);
    }
    void gradient(const Gradient &g, int dx, int dy, float &gx, float &gy) const
    {
        gx = gy = 0;
        const int x0 = x + dx, y0 = y + dy;
        const float w[4] = {w00, w01, w10, w11};
        for (int k = 0; k < 4; k++) {
            const int xi = x0 + (k & 1), yi = y0 + (k >> 1);
            if (xi < 0 || yi < 0 || xi >= g.width || yi >= g.height) continue;
            const int16_t *d = &g.d[(size_t(yi) * g.width + xi) * 2];
            gx += w[k] * d[0];
            gy += w[k] * d[1];
        }
    }
};

// calcOpticalFlowPyrLK() keeps the window's top-left inside its padded image.
inline bool window_inside(int x, int y, int window, int width, int height)
{
    return x >= -window && x < width && y >= -window && y < height;
}

}  // namespace

// calcOpticalFlowPyrLK() with no flags and the default 1e-4 minimum
// eigenvalue. Intensities are scaled by 32 to match the Scharr gradients.
int KLTTracker::State::track(int count, int win, int levels, int iterations, float epsilon)
{
    constexpr float FLT_SCALE = 1.f / (1 << 20);
    const float half_win = (win - 1) * .5f;
    levels = std::min(levels, std::min(previous->count, current->count));
    float *I = &window[0], *DX = I + win * win, *DY = DX + win * win;
    int tracked_count = 0;
    for (int k = 0; k < count; k++) {
        bool ok = true;
        float tx = 0, ty = 0;
        for (int level = levels; level >= 0; level--) {
            const Plane &prev = previous->level[level], &next = current->level[level];
            const float to_level = 1.f / float(1 << level);
            const float px = corners[2 * k] * to_level, py = corners[2 * k + 1] * to_level;
            if (level == levels) {
                tx = px;
                ty = py;
            } else {
                tx *= 2;
                ty *= 2;
            }
            const Bilinear at_prev(px - half_win, py - half_win);
            if (!window_inside(at_prev.x, at_prev.y, win, prev.width, prev.height)) {
                if (level == 0) ok = false;
                continue;
            }
            float a11 = 0, a12 = 0, a22 = 0;
            for (int y = 0; y < win; y++) {
                for (int x = 0; x < win; x++) {
                    const int i = y * win + x;
                    I[i] = 32 * at_prev.image(prev, x, y);
                    at_prev.gradient(gradient[level], x, y, DX[i], DY[i]);
                    a11 += DX[i] * DX[i];
                    a12 += DX[i] * DY[i];
                    a22 += DY[i] * DY[i];
                }
            }
            a11 *= FLT_SCALE;
            a12 *= FLT_SCALE;
            a22 *= FLT_SCALE;
            const float det = a11 * a22 - a12 * a12;
            const float min_eig = (a22 + a11 - std::sqrt((a11 - a22) * (a11 - a22) + 4 * a12 * a12)) / (2 * win * win);
            if (min_eig < 1e-4f || det < FLT_EPSILON) {
                if (level == 0) ok = false;
                continue;
            }
            const float inv_det = 1 / det;
            float last_dx = 0, last_dy = 0;
            for (int j = 0; j < iterations; j++) {
                const Bilinear at_next(tx - half_win, ty - half_win);
                if (!window_inside(at_next.x, at_next.y, win, next.width, next.height)) {
                    if (level == 0) ok = false;
                    break;
                }
                float b1 = 0, b2 = 0;
                for (int y = 0; y < win; y++) {
                    for (int x = 0; x < win; x++) {
                        const int i = y * win + x;
                        const float diff = 32 * at_next.image(next, x, y) - I[i];
                        b1 += diff * DX[i];
                        b2 += diff * DY[i];
                    }
                }
                b1 *= FLT_SCALE;
                b2 *= FLT_SCALE;
                const float dx = (a12 * b2 - a22 * b1) * inv_det, dy = (a12 * b1 - a11 * b2) * inv_det;
                tx += dx;
                ty += dy;
                if (dx * dx + dy * dy <= epsilon * epsilon) break;
                // Oscillating: settle halfway.
                if (j > 0 && std::fabs(dx + last_dx) < .01f && std::fabs(dy + last_dy) < .01f) {
                    tx -= dx * .5f;
                    ty -= dy * .5f;
                    break;
                }
                last_dx = dx;
                last_dy = dy;
            }
            if (ok && level == 0) {
                const Bilinear at_next(tx - half_win, ty - half_win);
                float sum = 0;
                for (int y = 0; y < win; y++)
                    for (int x = 0; x < win; x++) sum += std::fabs(32 * at_next.image(next, x, y) - I[y * win + x]);
                error[k] = sum / (32.f * win * win);
            }
        }
        tracked[2 * k] = tx;
        tracked[2 * k + 1] = ty;
        status[k] = ok;
        tracked_count += ok;
    }
    return tracked_count;
}

KLTTracker::KLTTracker() = default;
KLTTracker::~KLTTracker() = default;

bool KLTTracker::init(unsigned max_width, unsigned max_height, const KLTParams &params)
{
    _state.reset();
    const bool valid = (params.scale == .5f || params.scale == 1) && max_width <= 8192 && max_height <= 8192 && params.max_corners > 0 && params.max_corners <= 1000 &&
        params.corner_quality > 0 && params.corner_quality <= 1 && params.corner_distance >= 1 &&
        params.corner_distance <= 256 && params.min_tracked >= 0 && params.corner_block >= 3 &&
        params.corner_block <= MAX_BLOCK && params.corner_block % 2 == 1 && params.window >= 3 && params.retry_window >= 3 &&
        params.window <= 64 && params.retry_window <= 64 && params.levels >= 0 &&
        params.levels <= MAX_LEVELS && params.retry_levels >= 0 && params.retry_levels <= MAX_LEVELS &&
        params.iterations > 0 && params.retry_iterations > 0 && params.epsilon >= 0 && params.retry_epsilon >= 0;
    if (!valid) return false;
    std::unique_ptr<State> state(new (std::nothrow) State);
    if (!state) return false;
    state->params = params;
    if (!state->large_enough(int(max_width), int(max_height)) ||
        !state->allocate_all(scaled(int(max_width), params.scale), scaled(int(max_height), params.scale))) return false;
    state->input_width = int(max_width);
    state->input_height = int(max_height);
    _state = std::move(state);
    return true;
}

void KLTTracker::reset()
{
    if (_state) _state->have_previous = false;
}

KLTResult KLTTracker::update(const uint8_t *pixels, unsigned width, unsigned height, unsigned stride)
{
    KLTResult result;
    State *s = _state.get();
    if (!s) return result;
    if (!pixels || !s->large_enough(int(width), int(height)) || int(width) > s->input_width || int(height) > s->input_height ||
        stride < width) {
        s->have_previous = false;
        return result;
    }
    s->downscale(pixels, int(width), int(height), int(stride));
    s->build_pyramid(*s->current);
    const Plane &now = s->current->level[0], &before = s->previous->level[0];
    // Every outcome keeps this frame for the next update.
    auto keep = [s]() {
        std::swap(s->previous, s->current);
        s->have_previous = true;
    };
    if (!s->have_previous || now.width != before.width || now.height != before.height) {
        keep();
        result.status = KLTStatus::NO_PREVIOUS;
        return result;
    }
    for (int level = 0; level <= s->previous->count; level++) s->scharr(s->previous->level[level], s->gradient[level]);
    const int corners = s->find_corners();
    result.corners = uint16_t(corners);
    if (!corners) {
        keep();
        result.status = KLTStatus::NO_CORNERS;
        return result;
    }
    const KLTParams &p = s->params;
    if (s->track(corners, p.window, p.levels, p.iterations, p.epsilon) < p.min_tracked)
        s->track(corners, p.retry_window, p.retry_levels, p.retry_iterations, p.retry_epsilon);
    keep();
    // Mean motion weighted by inverse tracking error.
    double sum_x = 0, sum_y = 0, sum_weight = 0;
    for (int k = 0; k < corners; k++) {
        if (!s->status[k]) continue;
        const double weight = 1. / (double(s->error[k]) + 1e-6);
        sum_x += weight * (s->tracked[2 * k] - s->corners[2 * k]);
        sum_y += weight * (s->tracked[2 * k + 1] - s->corners[2 * k + 1]);
        sum_weight += weight;
        result.tracked++;
    }
    if (!result.tracked || !(sum_weight > 0)) {
        result.status = KLTStatus::NOT_TRACKED;
        return result;
    }
    result.flow_x = float(sum_x / sum_weight / p.scale);
    result.flow_y = float(sum_y / sum_weight / p.scale);
    result.status = KLTStatus::OK;
    return result;
}

}  // namespace opticalflow
