// Frame formats and the byte-at-a-time scanner shared by every receive path.
#pragma once

#include <string.h>

#include "wire.h"

namespace Gimbal {
namespace Protocol {

constexpr size_t A8_HEADER_SIZE = 11;
constexpr size_t A8_OVERHEAD = A8_HEADER_SIZE + 2;
constexpr size_t A8_PAYLOAD_MAX = 255;
constexpr size_t A8_FRAME_MAX = A8_OVERHEAD + A8_PAYLOAD_MAX;
constexpr size_t SIYI_HEADER_SIZE = 8;
constexpr size_t SIYI_OVERHEAD = SIYI_HEADER_SIZE + 2;
constexpr size_t SIYI_FRAME_MAX = A8_PAYLOAD_MAX;  // must fit one private frame
constexpr size_t MAVLINK_FRAME_MAX = 12 + 255 + 13;

struct Frame {
    enum class Kind : uint8_t { A8, SIYI, MAVLINK, UNKNOWN_MAVLINK };
    Kind kind;
    const uint8_t *data;  // the whole frame, valid only during the callback
    uint16_t size;
    uint64_t receipt_us;  // when its last byte arrived
};

// What a format makes of the bytes at a possible frame start. A complete frame has
// passed every checksum.
struct Scan {
    enum class Result : uint8_t { BAD, MORE, COMPLETE };
    Result result;
    uint16_t size;  // total needed for MORE, frame length for COMPLETE
    Frame::Kind kind;
};

Scan scan_a8(const uint8_t *data, size_t size);
Scan scan_siyi(const uint8_t *data, size_t size);
// SIYI and MAVLink 1 and 2 share one scanner, so bytes that look like an SDK request
// inside a valid MAVLink payload are never executed. MAVLink messages missing from the
// CRC table are refused, because their length cannot be trusted.
Scan scan_external(const uint8_t *data, size_t size);
// For bytes already protected by the private link's checksums: unknown MAVLink
// messages are accepted on their length alone.
Scan scan_camera_stream(const uint8_t *data, size_t size);

inline void count(uint32_t &counter)
{
    if (counter != UINT32_MAX) {
        counter++;
    }
}

struct Scanner_Counters {
    uint32_t frames;
    uint32_t rejected;  // possible starts that failed a length, field or checksum test
    uint32_t timeouts;
};

// Collects bytes until scan() accepts a frame. After a failed candidate it drops one
// byte and looks again, so a damaged or truncated frame never hides the next valid one.
// A pause of timeout_us abandons an unfinished frame, with the same search.
// Worst case work for one byte is a CRC over each possible start in CAPACITY bytes.
template <Scan (*scan)(const uint8_t *, size_t), size_t CAPACITY> class Scanner {
public:
    explicit Scanner(uint32_t timeout_us) : timeout_us_(timeout_us) {}

    template <typename Handler> void push(uint8_t byte, uint64_t now_us, Handler &&handler)
    {
        poll(now_us, handler);
        last_us_ = now_us;
        buffer_[size_++] = byte;  // search() always leaves room
        if (size_ >= needed_) {
            search(handler);
        }
    }

    template <typename Handler> void poll(uint64_t now_us, Handler &&handler)
    {
        if (size_ == 0 || (now_us >= last_us_ && now_us - last_us_ < timeout_us_)) {
            return;
        }
        count(counters_.timeouts);
        while (size_ != 0) {
            drop(1);
            search(handler);
        }
    }

    void reset()
    {
        size_ = 0;
        needed_ = 1;
    }

    const Scanner_Counters &counters() const { return counters_; }

private:
    void drop(size_t amount)
    {
        size_ -= amount;
        memmove(buffer_, buffer_ + amount, size_);
        needed_ = 1;
    }

    template <typename Handler> void search(Handler &handler)
    {
        size_t start = 0;
        needed_ = 1;
        while (start < size_) {
            const Scan found = scan(buffer_ + start, size_ - start);
            if (found.result == Scan::Result::MORE && found.size <= CAPACITY) {
                needed_ = found.size;
                break;
            }
            if (found.result == Scan::Result::COMPLETE) {
                count(counters_.frames);
                handler(Frame{found.kind, buffer_ + start, found.size, last_us_});
                start += found.size;
            } else {
                count(counters_.rejected);
                start++;
            }
        }
        const size_t needed = needed_;
        drop(start);
        needed_ = needed;
    }

    uint8_t buffer_[CAPACITY]{};
    size_t size_{};
    size_t needed_{1};
    uint64_t last_us_{};
    uint32_t timeout_us_;
    Scanner_Counters counters_{};
};

// Builders return the frame length, or 0 if it does not fit.
size_t build_a8(uint8_t *out, size_t capacity, uint8_t flags, uint16_t sequence, uint8_t command,
                const uint8_t *payload, size_t size);
size_t build_siyi(uint8_t *out, size_t capacity, uint8_t control, uint16_t sequence,
                  uint8_t opcode, const uint8_t *payload, size_t size);
size_t build_mavlink2(uint8_t *out, size_t capacity, uint8_t sequence, uint8_t system,
                      uint8_t component, uint32_t message_id, const uint8_t *payload, size_t size);

// Header fields of a validated MAVLink 1 or 2 frame.
struct Mavlink_View {
    uint8_t version;
    uint8_t system;
    uint8_t component;
    uint32_t message_id;
    const uint8_t *payload;
    uint8_t size;
};
Mavlink_View view_mavlink(const uint8_t *data);

}  // namespace Protocol
}  // namespace Gimbal
