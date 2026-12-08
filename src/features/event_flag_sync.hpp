#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/result.hpp"
#include "net/protocol.hpp"

namespace tetherless::features {

enum class SyncMode : uint8_t {
    solo = 0,
    host = 1,
    guest = 2,
    invader = 3,
};

struct EventFlagDelta {
    uint32_t flag_id{0};
    bool state{false};
};

struct InboundChunkResult {
    std::optional<std::vector<uint8_t>> completed_snapshot{};
    std::optional<net::SnapshotAck> ack_to_send{};
};

// Thread-safe, per-peer event-flag sync state machine.
// Fixes Bug #2 (chunked ACK'd snapshot transfer with bounded retries, isolated per peer)
// and Bug #6 (single atomic mode read + deterministic filter table).
class EventFlagSyncEngine {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = std::chrono::milliseconds;

    static constexpr uint32_t default_max_retries = 10;

    explicit EventFlagSyncEngine(Duration retransmit_timeout = Duration{500},
                                 uint32_t max_retries = default_max_retries) noexcept
        : retransmit_timeout_(retransmit_timeout), max_retries_(max_retries) {}

    void set_mode(SyncMode mode) noexcept { mode_.store(mode, std::memory_order_release); }
    [[nodiscard]] SyncMode mode() const noexcept { return mode_.load(std::memory_order_acquire); }

    void add_local_only_flag(uint32_t flag_id);
    void add_group_coordinated_flag(uint32_t flag_id);

    [[nodiscard]] bool should_broadcast_flag(uint32_t flag_id) const;
    [[nodiscard]] bool is_group_coordinated_flag(uint32_t flag_id) const;

    // Host side: per-peer chunked, ACK-tracked world flag snapshot
    [[nodiscard]] core::Result<std::vector<net::SnapshotChunk>> begin_outbound_snapshot(
        uint64_t peer_steam_id,
        std::span<const uint8_t> flag_memory,
        TimePoint now,
        std::size_t chunk_size = net::default_chunk_payload_size);

    void on_snapshot_ack(uint64_t peer_steam_id, const net::SnapshotAck& ack);
    void clear_peer_outbound(uint64_t peer_steam_id);

    // Returns any un-ACK'd chunks for this peer whose retransmit timer expired (bounded by max_retries_)
    [[nodiscard]] std::vector<net::SnapshotChunk> collect_retransmits(
        uint64_t peer_steam_id, TimePoint now);

    [[nodiscard]] bool is_outbound_complete(uint64_t peer_steam_id) const;

    // Guest side: accept incoming snapshot chunk; sets ack_to_send only for non-stale chunks
    [[nodiscard]] core::Result<InboundChunkResult> on_inbound_chunk(const net::SnapshotChunk& chunk);
    void reset_inbound();

private:
    struct PendingChunk {
        net::SnapshotChunk chunk{};
        TimePoint last_sent{};
        uint32_t retry_count{0};
        bool acked{false};
    };

    struct PeerOutboundState {
        uint32_t active_snapshot_id{0};
        std::vector<PendingChunk> chunks{};
    };

    mutable std::mutex mutex_{};
    std::atomic<SyncMode> mode_{SyncMode::solo};
    Duration retransmit_timeout_;
    uint32_t max_retries_;
    uint32_t next_snapshot_id_{1};
    std::unordered_map<uint64_t, PeerOutboundState> outbound_by_peer_{};
    net::SnapshotReassembler reassembler_{};
    std::unordered_set<uint32_t> local_only_flags_{};
    std::unordered_set<uint32_t> group_flags_{};
};

}  // namespace tetherless::features
