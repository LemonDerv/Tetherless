#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/result.hpp"
#include "features/event_flag_sync.hpp"
#include "net/peer_manager.hpp"
#include "net/steam_transport.hpp"

namespace tetherless::features {

[[nodiscard]] std::vector<uint8_t> encode_event_flag_delta(EventFlagDelta delta);
[[nodiscard]] core::Result<EventFlagDelta> decode_event_flag_delta(std::span<const uint8_t> payload);

struct WorldJoinInfo {
    uint64_t er_session_lobby_id{0};
};

// Validates that a 64-bit CSteamID is a genuine Steam Lobby ID
// (non-zero AccountID, valid EUniverse 1..4, k_EAccountTypeChat == 8, k_EChatInstanceFlagLobby == 0x40000).
[[nodiscard]] constexpr bool is_valid_steam_lobby_id(uint64_t steam_id) noexcept {
    const uint32_t account_id = static_cast<uint32_t>(steam_id & 0xFFFFFFFFULL);
    const uint32_t account_instance = static_cast<uint32_t>((steam_id >> 32U) & 0xFFFFFULL);
    const uint32_t account_type = static_cast<uint32_t>((steam_id >> 52U) & 0xFULL);
    const uint32_t universe = static_cast<uint32_t>((steam_id >> 56U) & 0xFFULL);
    constexpr uint32_t account_type_chat = 8U;
    constexpr uint32_t chat_instance_flag_lobby = 0x40000U;
    return account_id != 0U &&
           universe >= 1U && universe <= 4U &&
           account_type == account_type_chat &&
           (account_instance & chat_instance_flag_lobby) != 0U;
}

[[nodiscard]] std::vector<uint8_t> encode_world_join_info(WorldJoinInfo info);
[[nodiscard]] core::Result<WorldJoinInfo> decode_world_join_info(std::span<const uint8_t> payload);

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
    using WorldJoinInfoCallback = std::function<void(uint64_t host_steam_id, WorldJoinInfo info)>;

    SessionCoordinator(net::PeerManager& peers,
                       EventFlagSyncEngine& flag_sync,
                       net::SteamSessionTransport& transport) noexcept
        : peers_(peers), flag_sync_(flag_sync), transport_(transport) {}

    ~SessionCoordinator() = default;

    SessionCoordinator(const SessionCoordinator&) = delete;
    SessionCoordinator& operator=(const SessionCoordinator&) = delete;
    SessionCoordinator(SessionCoordinator&&) = delete;
    SessionCoordinator& operator=(SessionCoordinator&&) = delete;

    void set_snapshot_provider(SnapshotProvider provider);
    void set_snapshot_applied_callback(SnapshotAppliedCallback cb);
    void set_flag_delta_callback(FlagDeltaCallback cb);
    void set_peer_event_callback(PeerEventCallback cb);
    void set_handshake_callback(HandshakeCallback cb);
    void set_world_join_info_callback(WorldJoinInfoCallback cb);

    // Publishes the Host's live Elden Ring SessionSteam lobby ID and broadcasts it to connected guests.
    void set_host_world_join_info(std::optional<WorldJoinInfo> info);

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
    WorldJoinInfoCallback world_join_info_cb_{};
    std::optional<WorldJoinInfo> host_world_join_info_{};
    std::unordered_set<uint64_t> known_peers_{};
    std::unordered_set<uint64_t> peers_needing_snapshot_{};
    CoordinatorStats stats_{};
};

}  // namespace tetherless::features
