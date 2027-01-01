// Restarts with back-off for a peripheral that is useful but not needed for control.
#pragma once

#include <stdint.h>

namespace Gimbal {

enum class Link_Health : uint32_t { WORKING, RECOVERING, FAILED };

// All zero is the initial state.
class Recovery {
public:
    static constexpr uint32_t ATTEMPTS = 6;
    static constexpr uint32_t FIRST_WAIT_US = 20000;   // doubles each time, 1.3 s in all
    static constexpr uint32_t SLOW_WAIT_US = 1000000;  // between retries once it has failed
    static constexpr uint32_t SETTLED_US = 1000000;    // this long without a fault forgives

    // Call regularly. True when the caller must restart the peripheral now. After the
    // fast attempts health() is FAILED until a slow retry has worked for SETTLED_US.
    bool step(bool fault, uint64_t now_us)
    {
        if (!fault) {
            if (attempts_ != 0 && now_us - last_fault_us_ >= SETTLED_US) {
                attempts_ = 0;
                health_ = Link_Health::WORKING;
            }
            return false;
        }
        last_fault_us_ = now_us;
        if (attempts_ != 0 && now_us < next_us_) {
            return false;
        }
        if (attempts_ < ATTEMPTS) {
            next_us_ = now_us + (static_cast<uint64_t>(FIRST_WAIT_US) << attempts_);
            attempts_++;
            health_ = Link_Health::RECOVERING;
        } else {
            next_us_ = now_us + SLOW_WAIT_US;
            health_ = Link_Health::FAILED;
        }
        restarts_++;
        return true;
    }

    Link_Health health() const { return health_; }
    uint32_t restarts() const { return restarts_; }

private:
    Link_Health health_;
    uint32_t attempts_;
    uint32_t restarts_;
    uint64_t next_us_;
    uint64_t last_fault_us_;
};

}  // namespace Gimbal
