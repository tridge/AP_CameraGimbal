// Bounded byte queue for one producer and one consumer. Size must be a power of two.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Gimbal {

template <size_t SIZE> class Byte_Queue {
    static_assert(SIZE != 0 && (SIZE & (SIZE - 1)) == 0, "size must be a power of two");

public:
    size_t used() const { return head_ - tail_; }
    size_t space() const { return SIZE - used(); }

    void clear() { tail_ = head_; }  // consumer side

    // All or nothing, so a full queue never cuts a frame in half.
    bool push(const uint8_t *data, size_t length)
    {
        if (length > space()) {
            return false;
        }
        for (size_t i = 0; i < length; i++) {
            data_[(head_ + i) & (SIZE - 1)] = data[i];
        }
        head_ = head_ + length;
        return true;
    }

    size_t pop(uint8_t *data, size_t capacity)
    {
        size_t count = used() < capacity ? used() : capacity;
        for (size_t i = 0; i < count; i++) {
            data[i] = data_[(tail_ + i) & (SIZE - 1)];
        }
        tail_ = tail_ + count;
        return count;
    }

    void clear() { tail_ = head_; }  // consumer side

private:
    uint8_t data_[SIZE];
    volatile size_t head_;
    volatile size_t tail_;
};

}  // namespace Gimbal
