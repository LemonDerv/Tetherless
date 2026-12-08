#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

namespace tetherless::game {

// Bounded, two-lane thread-safe action queue posted from Tetherless's worker thread and
// executed on Elden Ring's main simulation thread (inside CSSessionManagerImp::Update).
// High-priority session lifecycle & snapshot actions cannot be starved or dropped by
// bursts of normal-priority incremental event-flag deltas.
class MainThreadActionQueue {
public:
    using Action = std::function<void(void* session_manager)>;

    explicit MainThreadActionQueue(std::size_t max_normal_actions = 256,
                                   std::size_t max_priority_actions = 64)
        : max_normal_actions_(max_normal_actions == 0 ? 1 : max_normal_actions),
          max_priority_actions_(max_priority_actions == 0 ? 1 : max_priority_actions) {}

    MainThreadActionQueue(const MainThreadActionQueue&) = delete;
    MainThreadActionQueue& operator=(const MainThreadActionQueue&) = delete;
    MainThreadActionQueue(MainThreadActionQueue&&) = delete;
    MainThreadActionQueue& operator=(MainThreadActionQueue&&) = delete;

    [[nodiscard]] bool enqueue_priority(Action action);
    [[nodiscard]] bool enqueue(Action action);
    std::size_t drain_and_execute(void* session_manager, std::size_t max_per_frame = 32);
    void clear();
    [[nodiscard]] std::size_t pending_count() const;

private:
    mutable std::mutex mutex_{};
    std::size_t max_normal_actions_;
    std::size_t max_priority_actions_;
    std::deque<Action> priority_queue_{};
    std::deque<Action> normal_queue_{};
};

}  // namespace tetherless::game
