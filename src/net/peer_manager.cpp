#include "net/peer_manager.hpp"

#include <algorithm>
#include <utility>

namespace tetherless::net {

bool PeerManager::upsert_peer(PeerInfo info) {
    if (info.steam_id == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = peers_[info.steam_id];
    slot.info = std::move(info);
    return true;
}

bool PeerManager::remove_peer(uint64_t steam_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return peers_.erase(steam_id) > 0;
}

std::optional<PeerInfo> PeerManager::find_peer(uint64_t steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = peers_.find(steam_id);
    if (it == peers_.end()) {
        return std::nullopt;
    }
    return it->second.info;
}

std::vector<PeerInfo> PeerManager::snapshot_peers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PeerInfo> out;
    out.reserve(peers_.size());
    for (const auto& [id, slot] : peers_) {
        out.push_back(slot.info);
    }
    return out;
}

std::vector<PeerInfo> PeerManager::snapshot_connected_peers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PeerInfo> out;
    out.reserve(peers_.size());
    for (const auto& [id, slot] : peers_) {
        if (slot.info.connected) {
            out.push_back(slot.info);
        }
    }
    return out;
}

std::size_t PeerManager::peer_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return peers_.size();
}

bool PeerManager::enqueue_inbound(uint64_t steam_id, DecodedPacket packet) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = peers_.find(steam_id);
    if (it == peers_.end()) {
        return false;
    }
    auto& queue = it->second.inbound_queue;
    if (queue.size() >= max_queued_packets_per_peer_ && !queue.empty()) {
        queue.pop_front();
    }
    queue.push_back(std::move(packet));
    return true;
}

std::vector<DecodedPacket> PeerManager::drain_inbound(uint64_t steam_id, std::size_t max_packets) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DecodedPacket> batch;
    const auto it = peers_.find(steam_id);
    if (it == peers_.end() || max_packets == 0) {
        return batch;
    }
    auto& queue = it->second.inbound_queue;
    const std::size_t count = std::min(max_packets, queue.size());
    batch.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        batch.push_back(std::move(queue.front()));
        queue.pop_front();
    }
    return batch;
}

}  // namespace tetherless::net
