#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <unordered_set>
#include <vector>

#include "core/result.hpp"
#include "features/event_flag_sync.hpp"
#include "net/peer_manager.hpp"
#include "net/steam_transport.hpp"

namespace tetherless::features {

[[nodiscard]] std::vector<uint8_t> encode_event_flag_delta(EventFlagDelta delta);
[[nodiscard]] core::Result<EventFlagDelta> decode_event_flag_delta(std::span<const uint8_t> payload);

struct CoordinatorStats {
    uint64_t snapshots_started{0};
    uint64_t snapshots_completed{0};
    uint64_t chunks_sent{0};
    uint64_t chunks_retransmitted{0};
    uint64_t acks_sent{0};
    uint64_t deltas_sent{0};
    uint64_t deltas_received{0};
};

// Platform-independent session packet coordinator bridging PeerManager, EventFlagSyncEngine,
// and SteamSessionTransport. Drives per-peer chunked event-flag snapshots, ACKs, bounded
// retransmits, peer join/leave cleanup, and live event-flag deltas.
class SessionCoordinator {
public:
    using Clock = EventFlagSyncEngine::Clock;
    using TimePoint = EventFlagSyncEngine::TimePoint;
    using SnapshotProvider = std::function<std::vector<uint8_t>()>;
    using SnapshotAppliedCallback = std::function<void(uint64_t host_steam_id, std::span<const uint8_t> blob)>;
    using FlagDeltaCallback = std::function<void(uint64_t sender_steam_id, EventFlagDelta delta)>;
    using PeerEventCallback = std::function<void(uint64_t peer_steam_id, const std::string& display_name, bool joined)>;
    using HandshakeCallback = std::function<void(uint64_t sender_steam_id, const std::string& display_name)>;

    SessionCoordinator(net::PeerManager& peers,
                       EventFlagSyncEngine& flag_sync,
                       net::SteamSessionTransport& transport) noexcept
        : peers_(peers), flag_sync_(flag_sync), transport_(transport) {}

    SessionCoordinator(const SessionCoordinator&) = delete;
    SessionCoordinator& operator=(const SessionCoordinator&) = delete;
    SessionCoordinator(SessionCoordinator&&) = delete;
    SessionCoordinator& operator=(SessionCoordinator&&) = delete;

    void set_snapshot_provider(SnapshotProvider provider);
    void set_snapshot_applied_callback(SnapshotAppliedCallback cb);
    void set_flag_delta_callback(FlagDeltaCallback cb);
    void set_peer_event_callback(PeerEventCallback cb);
    void set_handshake_callback(HandshakeCallback cb);

    // Broadcasts a single event-flag delta if allowed by EventFlagSyncEngine filter rules.
    std::size_t broadcast_flag_delta(EventFlagDelta delta);

    // Runs one non-blocking coordinator tick:
    //  1. Synchronizes Steam lobby roster into PeerManager.
    //  2. Polls bounded inbound P2P packets.
    //  3. Detects newly joined & departed peers (triggers chunked snapshots / cleans up state).
    //  4. Drains bounded control packets per peer with role/session authorization.
    //  5. Sends any due snapshot chunk retransmissions.
    void tick(TimePoint now, std::size_t max_packets_per_tick = 64);

    void reset();
    [[nodiscard]] CoordinatorStats stats() const;

private:
    void handle_peer_packet(
        net::SessionState session_state,
        const net::PeerInfo& sender,
        const net::DecodedPacket& pkt);
    [[nodiscard]] bool sync_outbound_snapshot_for_peer(uint64_t peer_id, TimePoint now);

    net::PeerManager& peers_;
    EventFlagSyncEngine& flag_sync_;
    net::SteamSessionTransport& transport_;

    mutable std::mutex tick_mutex_{};
    mutable std::mutex mutex_{};
    SnapshotProvider snapshot_provider_{};
    SnapshotAppliedCallback snapshot_applied_cb_{};
    FlagDeltaCallback flag_delta_cb_{};
    PeerEventCallback peer_event_cb_{};
    HandshakeCallback handshake_cb_{};
    std::unordered_set<uint64_t> known_peers_{};
    std::unordered_set<uint64_t> peers_needing_snapshot_{};
    CoordinatorStats stats_{};
};

}  // namespace tetherless::features
