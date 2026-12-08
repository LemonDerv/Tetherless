#include "game/main_thread_queue.hpp"

#include <algorithm>

namespace tetherless::game {

bool MainThreadActionQueue::enqueue_priority(Action action) {
    if (!action) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (priority_queue_.size() >= max_priority_actions_) {
        return false;
    }
    priority_queue_.push_back(std::move(action));
    return true;
}

bool MainThreadActionQueue::enqueue(Action action) {
    if (!action) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (normal_queue_.size() >= max_normal_actions_) {
        return false;
    }
    normal_queue_.push_back(std::move(action));
    return true;
}

std::size_t MainThreadActionQueue::drain_and_execute(void* session_manager, std::size_t max_per_frame) {
    if (max_per_frame == 0) {
        return 0;
    }

    std::vector<Action> batch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::size_t total = priority_queue_.size() + normal_queue_.size();
        const std::size_t take = std::min(max_per_frame, total);
        if (take == 0) {
            return 0;
        }
        batch.reserve(take);
        while (batch.size() < take && !priority_queue_.empty()) {
            batch.push_back(std::move(priority_queue_.front()));
            priority_queue_.pop_front();
        }
        while (batch.size() < take && !normal_queue_.empty()) {
            batch.push_back(std::move(normal_queue_.front()));
            normal_queue_.pop_front();
        }
    }

    for (auto& fn : batch) {
        if (fn) {
            try {
                fn(session_manager);
            } catch (...) {
                // Isolate action failures so remaining main-thread actions still execute.
            }
        }
    }
    return batch.size();
}

void MainThreadActionQueue::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    priority_queue_.clear();
    normal_queue_.clear();
}

std::size_t MainThreadActionQueue::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return priority_queue_.size() + normal_queue_.size();
}

}  // namespace tetherless::game
