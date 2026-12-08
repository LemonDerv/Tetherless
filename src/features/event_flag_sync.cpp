#include "features/event_flag_sync.hpp"

#include <algorithm>

namespace tetherless::features {

void EventFlagSyncEngine::add_local_only_flag(uint32_t flag_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    local_only_flags_.insert(flag_id);
}

void EventFlagSyncEngine::add_group_coordinated_flag(uint32_t flag_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    group_flags_.insert(flag_id);
}

bool EventFlagSyncEngine::should_broadcast_flag(uint32_t flag_id) const {
    if (flag_id == 0) {
        return false;
    }
    const SyncMode current = mode();
    if (current == SyncMode::solo || current == SyncMode::invader) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return local_only_flags_.find(flag_id) == local_only_flags_.end();
}

bool EventFlagSyncEngine::is_group_coordinated_flag(uint32_t flag_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return group_flags_.find(flag_id) != group_flags_.end();
}

core::Result<std::vector<net::SnapshotChunk>> EventFlagSyncEngine::begin_outbound_snapshot(
    uint64_t peer_steam_id,
    std::span<const uint8_t> flag_memory,
    TimePoint now,
    std::size_t chunk_size) {
    if (peer_steam_id == 0) {
        return core::Result<std::vector<net::SnapshotChunk>>::err("peer_steam_id must be non-zero");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    uint32_t snap_id = next_snapshot_id_++;
    if (snap_id == 0) {
        snap_id = next_snapshot_id_++;
    }

    auto split_res = net::split_snapshot(snap_id, flag_memory, chunk_size);
    if (!split_res) {
        return core::Result<std::vector<net::SnapshotChunk>>::err(split_res.error());
    }

    PeerOutboundState state{};
    state.active_snapshot_id = snap_id;
    state.chunks.reserve(split_res.value().size());

    std::vector<net::SnapshotChunk> initial_batch;
    initial_batch.reserve(split_res.value().size());
    for (const auto& c : split_res.value()) {
        state.chunks.push_back(PendingChunk{c, now, 0U, false});
        initial_batch.push_back(c);
    }

    outbound_by_peer_[peer_steam_id] = std::move(state);
    return core::Result<std::vector<net::SnapshotChunk>>::ok(std::move(initial_batch));
}

void EventFlagSyncEngine::on_snapshot_ack(uint64_t peer_steam_id, const net::SnapshotAck& ack) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = outbound_by_peer_.find(peer_steam_id);
    if (it == outbound_by_peer_.end() || ack.snapshot_id != it->second.active_snapshot_id) {
        return;
    }
    if (ack.chunk_index < it->second.chunks.size()) {
        it->second.chunks[ack.chunk_index].acked = true;
    }
}

void EventFlagSyncEngine::clear_peer_outbound(uint64_t peer_steam_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    outbound_by_peer_.erase(peer_steam_id);
}

std::vector<net::SnapshotChunk> EventFlagSyncEngine::collect_retransmits(
    uint64_t peer_steam_id, TimePoint now) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<net::SnapshotChunk> due;
    const auto it = outbound_by_peer_.find(peer_steam_id);
    if (it == outbound_by_peer_.end()) {
        return due;
    }

    for (auto& entry : it->second.chunks) {
        if (!entry.acked &&
            entry.retry_count < max_retries_ &&
            now >= entry.last_sent &&
            (now - entry.last_sent) >= retransmit_timeout_) {
            entry.last_sent = now;
            ++entry.retry_count;
            due.push_back(entry.chunk);
        }
    }
    return due;
}

bool EventFlagSyncEngine::is_outbound_complete(uint64_t peer_steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = outbound_by_peer_.find(peer_steam_id);
    if (it == outbound_by_peer_.end() || it->second.chunks.empty()) {
        return true;
    }
    return std::all_of(it->second.chunks.begin(), it->second.chunks.end(), [](const PendingChunk& p) {
        return p.acked;
    });
}

core::Result<InboundChunkResult> EventFlagSyncEngine::on_inbound_chunk(const net::SnapshotChunk& chunk) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t prev_active_id = reassembler_.active_snapshot_id();
    const bool is_stale = (prev_active_id != 0 && chunk.snapshot_id < prev_active_id);

    auto res = reassembler_.accept_chunk(chunk);
    if (!res) {
        return core::Result<InboundChunkResult>::err(res.error());
    }

    InboundChunkResult out{};
    out.completed_snapshot = std::move(res).value();
    if (!is_stale) {
        out.ack_to_send = net::SnapshotAck{chunk.snapshot_id, chunk.chunk_index, 0U};
    }
    return core::Result<InboundChunkResult>::ok(std::move(out));
}

void EventFlagSyncEngine::reset_inbound() {
    std::lock_guard<std::mutex> lock(mutex_);
    reassembler_.reset();
}

}  // namespace tetherless::features
