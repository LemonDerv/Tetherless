#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "net/protocol.hpp"

namespace tetherless::net {

enum class PeerRole : uint8_t {
    host = 0,
    wanderer = 1,
    invader = 2,
};

struct PeerInfo {
    uint64_t steam_id{0};
    PeerRole role{PeerRole::wanderer};
    std::string display_name{};
    bool connected{false};
    bool in_world{false};
};

// Thread-safe peer registry + bounded packet queue.
// Fixes Bug #1 (crash-on-disconnect out-of-bounds loop over live vector)
// and Bug #5 (104 KB/peer flat queue + unbounded main-thread drain loop).
class PeerManager {
public:
    explicit PeerManager(std::size_t max_queued_packets_per_peer = 256) noexcept
        : max_queued_packets_per_peer_(max_queued_packets_per_peer == 0 ? 1 : max_queued_packets_per_peer) {}

    bool upsert_peer(PeerInfo info);
    bool remove_peer(uint64_t steam_id);

    [[nodiscard]] std::optional<PeerInfo> find_peer(uint64_t steam_id) const;
    [[nodiscard]] std::vector<PeerInfo> snapshot_peers() const;
    [[nodiscard]] std::vector<PeerInfo> snapshot_connected_peers() const;
    [[nodiscard]] std::size_t peer_count() const;

    // Enqueue decoded packet for a peer. Drops oldest if queue is full to prevent OOM.
    bool enqueue_inbound(uint64_t steam_id, DecodedPacket packet);

    // Bounded per-frame drain (prevents main-thread freeze from packet floods).
    [[nodiscard]] std::vector<DecodedPacket> drain_inbound(
        uint64_t steam_id, std::size_t max_packets);

private:
    struct PeerSlot {
        PeerInfo info{};
        std::deque<DecodedPacket> inbound_queue{};
    };

    mutable std::mutex mutex_;
    std::size_t max_queued_packets_per_peer_;
    std::unordered_map<uint64_t, PeerSlot> peers_;
};

}  // namespace tetherless::net
