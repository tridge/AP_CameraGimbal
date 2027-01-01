// Bounded transmit side of one serial link.
#pragma once

#include <string.h>

#include "frames.h"

namespace Gimbal {
namespace Protocol {

enum class Priority : uint8_t { REPLY, FORWARD, TELEMETRY };
constexpr uint8_t PRIORITY_COUNT = 3;

struct Tx_Counters {
    uint32_t overflow[PRIORITY_COUNT];  // units refused because the queue was full
    uint32_t expired[PRIORITY_COUNT];   // units that waited too long to be sent
    uint32_t units;
};

// A ring of whole units, each with its length and queueing time. A unit that does not
// fit is refused completely, so the line never carries part of one.
template <size_t CAPACITY> class Unit_Ring {
public:
    bool push(const uint8_t *data, size_t size, uint64_t now_us)
    {
        if (size == 0 || size > UINT16_MAX || size + HEADER > CAPACITY - used_) {
            return false;
        }
        uint8_t header[HEADER];
        put_u16(header, static_cast<uint16_t>(size));
        memcpy(header + 2, &now_us, sizeof(now_us));
        write(header, HEADER);
        write(data, size);
        return true;
    }

    bool empty() const { return used_ == 0; }

    // Removes the header. The caller must then read or skip exactly size bytes.
    void open(size_t &size, uint64_t &queued_us)
    {
        uint8_t header[HEADER];
        read(header, HEADER);
        size = get_u16(header);
        memcpy(&queued_us, header + 2, sizeof(queued_us));
    }

    void read(uint8_t *data, size_t size)
    {
        for (size_t i = 0; i < size; i++) {
            data[i] = buffer_[(tail_ + i) % CAPACITY];
        }
        skip(size);
    }

    void skip(size_t size)
    {
        tail_ = (tail_ + size) % CAPACITY;
        used_ -= size;
    }

private:
    static constexpr size_t HEADER = 2 + sizeof(uint64_t);

    void write(const uint8_t *data, size_t size)
    {
        for (size_t i = 0; i < size; i++) {
            buffer_[(tail_ + used_ + i) % CAPACITY] = data[i];
        }
        used_ += size;
    }

    uint8_t buffer_[CAPACITY]{};
    size_t tail_{};
    size_t used_{};
};

// Three rings, highest priority first. A unit in progress always finishes before
// another starts, which keeps fragments of one packet together. Output is paced to
// the line rate. Units older than max_age_us are dropped, so a stalled link does not
// deliver old requests when it recovers.
template <size_t REPLY_SIZE, size_t FORWARD_SIZE, size_t TELEMETRY_SIZE> class Tx_Queue {
public:
    Tx_Queue(uint32_t bytes_per_s, uint32_t max_age_us)
        : bytes_per_s_(bytes_per_s), max_age_us_(max_age_us) {}

    bool push(Priority priority, const uint8_t *data, size_t size, uint64_t now_us)
    {
        bool queued = false;
        switch (priority) {
        case Priority::REPLY: queued = reply_.push(data, size, now_us); break;
        case Priority::FORWARD: queued = forward_.push(data, size, now_us); break;
        case Priority::TELEMETRY: queued = telemetry_.push(data, size, now_us); break;
        }
        if (!queued) {
            count(counters_.overflow[static_cast<uint8_t>(priority)]);
        }
        return queued;
    }

    // Copies up to capacity bytes that may be sent now.
    size_t pull(uint8_t *out, size_t capacity, uint64_t now_us)
    {
        refill(now_us);
        size_t done = 0;
        while (done < capacity && credit_ >= CREDIT_PER_BYTE) {
            if (remaining_ == 0 && !open(now_us)) {
                break;
            }
            size_t amount = capacity - done;
            amount = amount < remaining_ ? amount : remaining_;
            const size_t allowed = static_cast<size_t>(credit_ / CREDIT_PER_BYTE);
            amount = amount < allowed ? amount : allowed;
            switch (active_) {
            case Priority::REPLY: reply_.read(out + done, amount); break;
            case Priority::FORWARD: forward_.read(out + done, amount); break;
            case Priority::TELEMETRY: telemetry_.read(out + done, amount); break;
            }
            done += amount;
            remaining_ -= amount;
            credit_ -= amount * CREDIT_PER_BYTE;
        }
        return done;
    }

    const Tx_Counters &counters() const { return counters_; }

private:
    static constexpr uint64_t CREDIT_PER_BYTE = 1000000;
    static constexpr uint64_t BURST_BYTES = 64;

    void refill(uint64_t now_us)
    {
        const uint64_t limit = BURST_BYTES * CREDIT_PER_BYTE;
        if (now_us > last_us_) {
            const uint64_t elapsed = now_us - last_us_;
            credit_ = elapsed > 1000000 ? limit : credit_ + elapsed * bytes_per_s_;
            credit_ = credit_ < limit ? credit_ : limit;
        }
        last_us_ = now_us;
    }

    template <size_t N> bool open_ring(Unit_Ring<N> &ring, Priority priority, uint64_t now_us)
    {
        while (!ring.empty()) {
            uint64_t queued_us;
            ring.open(remaining_, queued_us);
            if (now_us >= queued_us && now_us - queued_us <= max_age_us_) {
                active_ = priority;
                count(counters_.units);
                return true;
            }
            ring.skip(remaining_);
            remaining_ = 0;
            count(counters_.expired[static_cast<uint8_t>(priority)]);
        }
        return false;
    }

    bool open(uint64_t now_us)
    {
        return open_ring(reply_, Priority::REPLY, now_us) ||
               open_ring(forward_, Priority::FORWARD, now_us) ||
               open_ring(telemetry_, Priority::TELEMETRY, now_us);
    }

    Unit_Ring<REPLY_SIZE> reply_{};
    Unit_Ring<FORWARD_SIZE> forward_{};
    Unit_Ring<TELEMETRY_SIZE> telemetry_{};
    size_t remaining_{};
    Priority active_{};
    uint64_t credit_{};
    uint64_t last_us_{};
    uint32_t bytes_per_s_;
    uint32_t max_age_us_;
    Tx_Counters counters_{};
};

}  // namespace Protocol
}  // namespace Gimbal
