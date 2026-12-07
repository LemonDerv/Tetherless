#pragma once

#include <chrono>
#include <cstdint>
#include <random>

namespace tetherless::core {

// Replaces ersc.dll's broken 1.0f / dt and signed rdtsc() % 30 + 10 timers (Bug #4).
// Supports injected fake clocks for deterministic unit tests.
class PeriodicTimer {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = std::chrono::milliseconds;

    PeriodicTimer(Duration min_interval, Duration max_interval, uint64_t seed = 0x9E3779B97F4A7C15ULL)
        : min_interval_(min_interval < Duration{1} ? Duration{1} : min_interval),
          max_interval_(max_interval < min_interval_ ? min_interval_ : max_interval),
          rng_(seed),
          current_interval_(pick_next_interval()) {}

    [[nodiscard]] bool tick(TimePoint now) noexcept {
        if (!initialized_) {
            last_trigger_ = now;
            initialized_ = true;
            return false;
        }
        if (now <= last_trigger_) {
            return false;
        }
        if (now - last_trigger_ >= current_interval_) {
            last_trigger_ = now;
            current_interval_ = pick_next_interval();
            return true;
        }
        return false;
    }

    [[nodiscard]] Duration current_interval() const noexcept { return current_interval_; }

    void reset(TimePoint now) {
        last_trigger_ = now;
        initialized_ = true;
        current_interval_ = pick_next_interval();
    }

private:
    [[nodiscard]] Duration pick_next_interval() {
        if (min_interval_ == max_interval_) {
            return min_interval_;
        }
        std::uniform_int_distribution<int64_t> dist(min_interval_.count(), max_interval_.count());
        return Duration{dist(rng_)};
    }

    Duration min_interval_;
    Duration max_interval_;
    std::mt19937_64 rng_;
    Duration current_interval_;
    TimePoint last_trigger_{};
    bool initialized_{false};
};

}  // namespace tetherless::core
