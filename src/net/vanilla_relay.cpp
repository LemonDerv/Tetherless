#include "net/vanilla_relay.hpp"

#include <algorithm>

namespace tetherless::net {

bool VanillaRelayQueue::enqueue_inbound(uint64_t sender_steam_id, std::span<const uint8_t> payload) {
    if (sender_steam_id == 0 ||
        payload.size() < min_vanilla_datagram_bytes ||
        payload.size() > max_vanilla_datagram_bytes) {
        inbound_dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    VanillaRelayFrame frame{};
    frame.sender_steam_id = sender_steam_id;
    frame.payload.assign(payload.begin(), payload.end());

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= max_frames_) {
            queue_.pop_front();
            inbound_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        queue_.push_back(std::move(frame));
    }
    inbound_queued_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::vector<VanillaRelayFrame> VanillaRelayQueue::drain_inbound(std::size_t max_count) {
    std::vector<VanillaRelayFrame> out;
    if (max_count == 0) {
        return out;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t take = std::min(max_count, queue_.size());
    out.reserve(take);
    for (std::size_t i = 0; i < take; ++i) {
        out.push_back(std::move(queue_.front()));
        queue_.pop_front();
    }
    return out;
}

void VanillaRelayQueue::record_outbound_relayed() noexcept {
    outbound_relayed_.fetch_add(1, std::memory_order_relaxed);
}

void VanillaRelayQueue::record_inbound_delivered(uint64_t count) noexcept {
    inbound_delivered_.fetch_add(count, std::memory_order_relaxed);
}

void VanillaRelayQueue::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
}

std::size_t VanillaRelayQueue::queued_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

VanillaRelayStats VanillaRelayQueue::stats() const noexcept {
    return VanillaRelayStats{
        outbound_relayed_.load(std::memory_order_relaxed),
        inbound_queued_.load(std::memory_order_relaxed),
        inbound_delivered_.load(std::memory_order_relaxed),
        inbound_dropped_.load(std::memory_order_relaxed),
    };
}

}  // namespace tetherless::net
